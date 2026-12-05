// GPU side of the hybrid backend (M6): evaluates a TreeLayout's river terminal batches on the GPU, in place
// in the solver's arena, one asynchronous submission per (chunk, traverser).
//
// Plain C++ header (the Metal objects live behind a pimpl), so solver code in .cpp files can include it;
// the implementation and gs::metal::Context are Objective-C++.
//
// Setup (constructor, once per solve): wraps the arena's scratch region zero-copy, builds or takes the
// RiverTerminalIndex tables of both traversal directions over TreeLayout::unique_river_boards(), uploads
// them with river_board_index(), the per-kind payoffs and every (traverser, chunk, kind) TerminalParams,
// and builds the pipelines (plus an indirect command buffer in EncodeMode::kIndirect). After that,
// submit() creates nothing but one command buffer and one compute encoder, and allocates nothing on the
// heap on our side.
//
// Per iteration (see docs/design/gpu_pipeline.md for the full M6 loop):
//   acquire(c): no submission still in flight uses chunk c's scratch rows (its ring slot)
//   CPU writes the reach rows of chunk c's river terminals   -> t = submit(c, p)
//   ... CPU works on other chunks ...                       -> wait(t) (or poll(t))
//   CPU reads the cfv rows of chunk c (TreeLayout::cfv_offset) in the bottom-up pass.
//
// Errors: a command buffer that fails on the GPU is fatal: every later submit / wait / wait_all throws
// std::runtime_error. In WaitMode::kEventSpin, wait(t) may return as soon as the GPU signals t's event,
// before t's completion handler has recorded a failure; the failure is then reported by a later
// submit / wait, and at the latest by wait_all(). Use WaitMode::kHandler for per-ticket error reporting.
//
// Threading: acquire / submit / poll / wait / wait_all are called from one thread (the solver's orchestrating thread).
// Metal's completion handlers run on Metal's own threads and only touch per-slot atomics and the
// pipeline's failure atomic.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace gs {
class Arena;
class TreeLayout;
class RiverTerminalIndex;
}  // namespace gs

namespace gs::metal {

class Context;

// Which river terminal batches of a chunk to evaluate.
enum TerminalKinds : unsigned { kFoldTerminals = 1, kShowdownTerminals = 2, kAllTerminals = 3 };

enum class EncodeMode : uint8_t {
  kDirect,    // encode the chunk's dispatches (pipeline, 9 buffer bindings each) into a fresh encoder
  kIndirect,  // replay the chunk's prebuilt commands from one indirect command buffer (built at setup)
};

enum class WaitMode : uint8_t {
  kHandler,    // completion: a per-slot atomic set by the command buffer's completed handler
  kEventSpin,  // completion: also poll the slot's MTLSharedEvent, which the GPU signals at the end of the
               // command buffer (earlier than the handler; see the design note for measured latencies).
               // GPU failures may be reported one call late (see "Errors" above).
};

struct TerminalPipelineOptions {
  // Kernel configuration (PLAN §3b best: showdown 4 lanes / 512 threads, fold 4 lanes / 64 threads).
  // Lanes in {1, 2, 4} and must divide LayoutOptions::terminal_lanes; threads a multiple of 32.
  int showdown_lanes = 4, showdown_threads = 512;
  int fold_lanes = 4, fold_threads = 64;
  // Submissions in flight at once (one resource slot each). 0 = min(scratch_ring or 3, num_chunks).
  int max_in_flight = 0;
  EncodeMode encode = EncodeMode::kDirect;
  WaitMode wait = WaitMode::kEventSpin;
  // Fold and showdown batches of a chunk touch disjoint rows, so by default they go into one
  // MTLDispatchTypeConcurrent encoder and may overlap on the GPU.
  bool concurrent_dispatch = true;
  // wait(): spin this long (polling) before blocking on the slot's atomic.
  double spin_us = 200;
};

// Handle of one submission (sequence number; 0 = none).
struct TerminalTicket {
  uint64_t seq = 0;
  explicit operator bool() const { return seq != 0; }
};

// Host time in seconds (mach_absolute_time), the timebase of MTLCommandBuffer GPUStartTime / GPUEndTime.
double host_time_seconds();

// Timing of a completed submission (host_time_seconds()).
struct SubmissionTiming {
  double submit_begin = 0, submit_end = 0;  // CPU: inside submit() (encode + commit)
  double gpu_start = 0, gpu_end = 0;        // MTLCommandBuffer GPUStartTime / GPUEndTime
  double gpu_seconds() const { return gpu_end - gpu_start; }
};

class TerminalPipeline {
 public:
  // `layout` and `arena` (sized layout.arena_bytes()) must outlive the pipeline. Only the scratch region is
  // wrapped for the GPU (regrets and cumulative strategy are never touched). `tables[p]`, if given, is the
  // RiverTerminalIndex of traverser p (trav = hands(p), opp = hands(1 - p)) over
  // layout.unique_river_boards(); it is only read during construction. Missing tables are built here.
  // Throws std::invalid_argument on an inconsistent configuration and std::runtime_error on Metal failures.
  TerminalPipeline(Context& ctx, const TreeLayout& layout, Arena& arena,
                   const TerminalPipelineOptions& opts = {},
                   std::array<const RiverTerminalIndex*, 2> tables = {nullptr, nullptr});
  ~TerminalPipeline();  // waits for every submission in flight
  TerminalPipeline(const TerminalPipeline&) = delete;
  TerminalPipeline& operator=(const TerminalPipeline&) = delete;

  // Blocks until no submission in flight touches the scratch rows of (`chunk`, `kinds`): the same chunk with
  // a common kind, or, when the river scratch is pooled, any chunk with the same chunk % scratch_ring.
  // Call it before the CPU starts writing the chunk's rows (top-down); that is when the hazard starts.
  // In the M6 loop it returns at once (the ring-mate was waited for before its bottom-up).
  void acquire(int chunk, unsigned kinds = kAllTerminals);

  // Enqueue every river terminal batch of `chunk` for `traverser` (one command buffer) and return at once.
  // The reach rows of those terminals must be written before the call; their cfv rows
  // (TreeLayout::cfv_offset) are valid once the ticket completes. If the next of the max_in_flight()
  // round-robin slots is busy, blocks until its submission completes.
  // Throws std::logic_error if a submission still running on the GPU touches the same scratch rows (see
  // acquire()). This check is a debugging aid that runs after the fact: by the time of the call the caller
  // has already written the rows, so call acquire() first. Fold and showdown batches of one chunk touch
  // disjoint rows, so they may be submitted separately and run concurrently.
  // A chunk without river terminals (or `kinds` selecting none) yields a trivially completing ticket.
  TerminalTicket submit(int chunk, int traverser, unsigned kinds = kAllTerminals);

  bool poll(TerminalTicket t) const;  // true once the GPU work of `t` has finished
  void wait(TerminalTicket t);        // blocks until poll(t); throws std::runtime_error on a GPU failure
  void wait_all();                    // waits for every submission and its handler; reports any GPU failure

  // Timing of `t` after wait(t) / poll(t) returned true. Valid until max_in_flight() later submissions.
  SubmissionTiming timing(TerminalTicket t);

  int max_in_flight() const;
  int num_chunks() const;
  // (terminal slot, board) items of one chunk, lane padding included (what the kernels process).
  // Throw std::invalid_argument if `chunk` is out of range.
  int64_t items(int chunk, unsigned kinds = kAllTerminals) const;
  int64_t real_items(int chunk, unsigned kinds = kAllTerminals) const;  // without padding
  size_t table_bytes() const;    // static GPU tables (both directions), payoffs, params, board index
  size_t scratch_bytes() const;  // bytes of the wrapped scratch region

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs::metal
