// The CUDA terminal backend of the exact K-card engine (PL4g, docs/design/pl4g.md §2.3): an OmahaTerminalBackend
// that evaluates a batch of fold / showdown tasks with the Omaha terminal kernel (cuda/omaha_launch.h).
//
// At construction it uploads both hand lists (subset ids, masks, identical-hand maps) and, with showdowns, the
// rank groups of every river board with the per-board group orders (counting sort on the host). Per evaluate():
// tasks and the reach block go to the device (pinned host blocks from host_rows), one launch, the output block
// comes back, then the stream is synchronized. Plain C++ header; CUDA builds only (gpusolver_cuda_hybrid).
#pragma once

#include <memory>
#include <string>

#include "gpusolver/omaha_offload.hpp"

namespace gs::cuda {

struct OmahaCudaOptions {
  int device = 0;
  int threads = 512;        // per block (multiple of 32, 64..1024)
  int blocks = 0;           // persistent blocks; 0: one wave (multiprocessors x blocks per multiprocessor)
  int split = 0;             // blocks per task; 0: automatic (spread a small batch over the grid, at most 4)
  uint32_t shared_bins = 0;  // bins in shared memory (the smallest subsets first); 0: the zero bin and the subsets
                             // of at most two cards, as far as they fit
};

// The kernel's launch shape for a backend (after construction).
struct OmahaCudaShape {
  int threads = 0, blocks = 0;
  uint32_t shared_bins = 0, num_bins = 0;
};

class OmahaTerminals;  // implementation (omaha_backend.cpp)

// Builds the backend; throws std::runtime_error when the device is missing, an allocation fails or the kernel does not
// fit, and std::invalid_argument for an incomplete setup or options the device cannot run (shared_bins above its
// shared memory).
std::unique_ptr<OmahaTerminalBackend> make_omaha_terminals(const OmahaTerminalSetup& setup, OmahaCudaOptions o = {});
// The launch shape of a backend made by make_omaha_terminals (nullopt-like zeros for another backend).
OmahaCudaShape omaha_terminals_shape(const OmahaTerminalBackend& b);

// An OmahaSolverOptions::terminals factory on device o.device, or an empty factory (and *why set) when there is no
// usable CUDA device.
OmahaTerminalFactory omaha_terminal_factory(OmahaCudaOptions o = {}, std::string* why = nullptr);

}  // namespace gs::cuda
