// Terminal offload for the exact K-card engine (PLO package PL4g, docs/design/pl4g.md §2.3).
//
// OmahaSolver evaluates fold and showdown terminals with k_fold / k_showdown (omaha_terminal.hpp) unless its
// options carry an OmahaTerminalFactory. With one, river roots and turn roots run the batched river pass
// (pl4g.md §3.2): the solver writes the opponent reach rows of a batch of (river board, terminal) evaluations into
// a host row block, the backend evaluates every task of the batch, and the solver reads the traverser rows back.
// The backend sees no tree: a task is (reach row, output row, board, payoff); PL14's full-width trainer can drive
// the same backends.
//
// make_cpu_omaha_terminals is the reference backend (the CPU kernels, one task per pool task); with it the batched
// pass is bitwise the engine without a backend. The CUDA backend is gs::cuda::omaha_terminal_factory
// (src/cuda/omaha_backend.hpp, CUDA builds only).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_terminal.hpp"

namespace gs {

class ThreadPool;

enum : uint32_t { kOmahaFold = 0, kOmahaShowdown = 1 };

// One terminal evaluation: out[out_off + i] for every traverser hand i from reach[reach_off + j] for every opponent
// hand j (floats into the batch's row blocks). Field for field the CUDA kernel's GsOmahaTask (48 bytes).
struct OmahaTerminalTask {
  uint64_t reach_off = 0;
  uint64_t out_off = 0;
  CardMask board = 0;     // the terminal's board: traverser and opponent hands touching it are dead
  double payoff = 0;      // per unit of compatible opponent reach (solver.hpp units: payoff / N)
  double rake_pay = 0;    // raked showdowns: the tie term per unit of the whole compatible reach; 0 otherwise
  uint32_t kind = kOmahaFold;
  uint32_t river = 0;     // showdowns: board index of OmahaTerminalSetup::ranks
};
static_assert(sizeof(OmahaTerminalTask) == 48);

// What a backend is built from. Everything outlives the backend (the solver owns it).
struct OmahaTerminalSetup {
  const HandSet* hands[2] = {nullptr, nullptr};
  const SubsetIndex* subsets = nullptr;
  const OmahaRiverRanks* ranks = nullptr;  // null when the tree has no showdown
  ThreadPool* pool = nullptr;              // the solver's pool (the CPU backend runs its tasks on it)
};

class OmahaTerminalBackend {
 public:
  virtual ~OmahaTerminalBackend();
  virtual const char* name() const = 0;
  // Host row block `which` (0: reach rows, 1: output rows) of at least `floats` floats; the backend may return
  // pinned memory. Valid until the next host_rows(which, ...) call or the backend's destruction; contents are kept
  // when the block does not grow.
  virtual float* host_rows(int which, size_t floats) = 0;
  // Evaluates every task for traverser `trav` (hands[trav] are the traverser's): reads reach[0, reach_floats),
  // writes the tasks' output rows inside out[0, out_floats). Synchronous. `reach` and `out` are the blocks of
  // host_rows(0 / 1). Throws std::runtime_error on a device error.
  virtual void evaluate(int trav, const float* reach, size_t reach_floats, float* out, size_t out_floats,
                        std::span<const OmahaTerminalTask> tasks) = 0;
  // The solver's pool changed (OmahaSolver::set_num_threads); backends that use the pool rebind to it.
  virtual void set_pool(ThreadPool*) {}
  virtual size_t host_bytes() const = 0;    // row blocks and staging
  virtual size_t device_bytes() const = 0;  // device tables, blocks and scratch (0 for the CPU backend)
};

using OmahaTerminalFactory = std::function<std::unique_ptr<OmahaTerminalBackend>(const OmahaTerminalSetup&)>;

// The reference backend: k_fold / k_showdown per task, tasks in parallel on setup.pool (one TerminalScratch per
// pool participant).
std::unique_ptr<OmahaTerminalBackend> make_cpu_omaha_terminals(const OmahaTerminalSetup& setup);

}  // namespace gs
