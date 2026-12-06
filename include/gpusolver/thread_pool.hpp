// Fixed-size thread pool for the CPU solver backends (M4) and the hybrid backend (M6).
// Design and measurements: docs/design/threading.md.
//
// * Workers are created once, at construction. The calling ("master") thread is participant 0 and does
//   work too, so a pool of N threads owns N - 1 OS threads.
// * `parallel_for(begin, end, grain, body)`: dynamic scheduling over chunks of `grain` indices (claimed
//   with one atomic fetch_add each). Returns when every index has run. Body signature
//   `body(size_t i, int worker)` or `body(size_t chunk_begin, size_t chunk_end, int worker)`. Workers that
//   are slow to wake simply miss the call; the master never waits for them.
// * `team(body)`: a parallel region for level-synchronous passes without a master round trip per level.
//   `body(Team&)` runs once on each of the N participants. Inside it:
//   - `Team::for_each(begin, end, grain, f)` is one level: a dynamic loop shared by the participants that
//     returns once every item of the level has finished. It is *not* a barrier between participants: a
//     participant that arrives after the level finished skips it, so one late or descheduled thread does
//     not stall every level (it does stall the end of `team`, which waits for all N to run `body`).
//     Ordering: item writes of level l happen-before anything after for_each(l) on every participant.
//   - `Team::single(f)`: a level of one item (serial code between levels, e.g. a reduction).
//   - `Team::barrier()`: a full barrier of all N participants (orders all their writes; waits for all).
//   Code outside for_each / single / barrier runs unsynchronized on each participant: it should only touch
//   participant-private data (its scratch, locals).
// * Per-participant scratch: `scratch(worker)`, sized at setup, aligned to kCacheLine (128 bytes on M-series),
//   padded so neighbouring workers never share a line.
// * No heap allocation and no system call per call while workers are spinning; idle workers spin for
//   `spin_ns` and then block on a futex-style wait (`std::atomic::wait`, `__ulock` on Darwin).
//
// Threading rules:
// * One master at a time: `parallel_for` / `team` may be called from any thread, but not concurrently from
//   two threads (throws std::logic_error).
// * Nested calls (from inside a body, on any participant) run inline on the calling participant, with the
//   same worker index, so scratch indexing stays valid. A nested `team` is a team of size 1.
// * Every participant of a team must make the same sequence of for_each / single / barrier calls with the
//   same ranges.
// * Exceptions: the first exception thrown by a body is captured and rethrown from the outer call on the
//   master once every participant has left the call. In `parallel_for`, chunks not yet started are skipped.
//   In `team`, the region is broken as soon as an exception leaves an item of `for_each` / `single`, or
//   leaves the team body: participants waiting in (or later reaching) `for_each` / `single` / `barrier`
//   unwind with an internal exception, so the region ends without deadlock. The item's exception still
//   propagates out of `for_each` / `single` on the participant that ran it, and a body may catch it, but
//   the region stays broken: that participant's next for_each / single / barrier unwinds too, and `team`
//   rethrows the item's exception on the master even though the body caught it. Exceptions after the
//   first are dropped. A body that catches the internal unwind (catch (...)) must rethrow it.
// * An item body must not call for_each / single / barrier on the enclosing Team (it would desynchronize
//   the level count); calling the pool itself from an item is fine (runs inline, see above).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

#include "gpusolver/platform.hpp"

namespace gs {

// Apple QoS classes. On Apple Silicon, kUserInteractive / kUserInitiated threads are scheduled on P-cores
// first and spill to E-cores; kUtility and kBackground prefer (kBackground: are limited to) E-cores.
// Linux has no QoS: the classes are per-thread nice values above the process's base nice (the main thread's
// at startup), in the same order:
//
//   class              nice      policy
//   kUserInteractive   base      SCHED_OTHER
//   kUserInitiated     base + 3  SCHED_OTHER
//   kDefault           base + 5  SCHED_OTHER
//   kUtility           base + 10 SCHED_BATCH
//   kBackground        19        SCHED_BATCH
//
// (capped at 19). Moving a thread to a lower class never needs privileges; moving it back up lowers its nice
// value, which an unprivileged thread cannot do (CAP_SYS_NICE or RLIMIT_NICE): set_current_thread_qos then
// returns false and the thread stays where it was. New threads inherit their creator's nice value. SCHED_IDLE
// and negative nice values are not used. A higher class therefore needs a new thread that never went down:
// start_thread_at_base_priority makes one (ThreadPool respawns its workers on a raise, the job worker hands
// itself over to a fresh thread before a build or a performance change).
enum class ThreadQos { kUserInteractive, kUserInitiated, kDefault, kUtility, kBackground };

struct CpuTopology {
  int performance_cores = 0;  // macOS: hw.perflevel0.physicalcpu. Linux: physical cores of the fastest class
  int efficiency_cores = 0;   // macOS: hw.perflevel1.physicalcpu. Linux: physical cores clearly slower
                              // (cpu_capacity or max frequency < 80% of the fastest). 0 with one core type
  int logical_cpus = 0;       // macOS: hw.ncpu. Linux: CPUs in the process's affinity mask
};
CpuTopology cpu_topology();

// Sets the calling thread's QoS class. Returns false if the call failed (Linux: also when the class is above
// the thread's current one and the process may not lower nice values; nothing changes then).
bool set_current_thread_qos(ThreadQos qos);
#if defined(__linux__)
// The nice value set_current_thread_qos gives `qos` (the table above).
int thread_qos_nice(ThreadQos qos);
#endif

// The calling thread's QoS class. macOS: from qos_class_self() (nullopt for QOS_CLASS_UNSPECIFIED).
// Linux: the class last applied by set_current_thread_qos on this thread (nullopt if never), since the
// scheduler cannot tell kUserInteractive from kDefault.
std::optional<ThreadQos> current_thread_qos();

// Starts fn on a new thread that can take every class. Linux: the thread is created by a launcher thread that
// never changes its class (made at the first set_current_thread_qos, before anything goes down), so it starts
// at the base nice with SCHED_OTHER whatever the calling thread's class. Elsewhere a plain std::thread (QoS
// classes can be raised again). Throws std::system_error like std::thread.
std::thread start_thread_at_base_priority(std::function<void()> fn);

// True if the calling thread went below the process's base priority in a way it cannot undo (Linux: its nice
// value is above the base), so set_current_thread_qos may refuse a higher class. Always false elsewhere.
bool current_thread_below_base_priority();

// Names the calling thread for debuggers and profilers (Linux keeps the first 15 characters).
void set_current_thread_name(const char* name);

// macOS only (returns false elsewhere): makes the calling thread a Mach time-constraint ("real-time") thread: every `period_ns` it needs about
// `computation_ns` of CPU within `constraint_ns` of waking. The scheduler then preempts ordinary
// (QoS) threads, including spinning pool workers, to run it. For the M6 GPU-feeder thread. Returns false
// if the call failed. Darwin requires computation >= 50 us; smaller values are raised to that. Keep the
// computation honest: a thread that overruns is demoted by the kernel.
bool set_current_thread_time_constraint(std::int64_t period_ns, std::int64_t computation_ns,
                                        std::int64_t constraint_ns);

// Default participant count for CFR work: every core (P + E). See docs/design/threading.md.
int default_thread_count();

inline constexpr std::size_t kCacheLine = platform::PlatformTraits::kCacheLine;  // 128 on Apple M-series, else 64

struct ThreadPoolOptions {
  int num_threads = 0;            // participants including the calling thread; <= 0: default_thread_count()
  std::size_t scratch_bytes = 0;  // per participant, rounded up to kCacheLine
  // For the pool's own threads. Use kUtility when Metal (M6) or a GUI must keep running while the pool
  // saturates the cores: same throughput, but 12 busy user-interactive workers starve Metal's submission
  // and completion threads for milliseconds (docs/design/threading.md §3.6, §5.2).
  ThreadQos qos = ThreadQos::kUserInteractive;
  std::int64_t spin_ns = 100'000;  // idle workers spin this long before blocking (0: block at once)
};

class ThreadPool;

namespace detail {
using ChunkFn = void (*)(void* ctx, std::size_t begin, std::size_t end, int worker);
struct TeamAbort {};  // unwinds participants of a team after another participant threw
template <class Fn>
struct TeamCtx {
  ThreadPool* pool;
  Fn* fn;
};
}  // namespace detail

// One participant's handle inside `ThreadPool::team`.
class Team {
 public:
  int worker() const { return worker_; }  // participant index in [0, size()); 0 is the master
  int size() const { return size_; }
  std::span<std::byte> scratch() const;

  // One level: dynamic loop over [begin, end), returns when all its items are done (see the file comment).
  // `grain` 0 picks a default. Body signatures as for parallel_for.
  template <class F>
  void for_each(std::size_t begin, std::size_t end, std::size_t grain, F&& body);

  // A level of one item: f() runs on exactly one participant.
  template <class F>
  void single(F&& f) {
    for_each(0, 1, 1, [&](std::size_t, int) { f(); });
  }

  // Full barrier of all participants.
  void barrier();

 private:
  friend class ThreadPool;
  Team(ThreadPool* pool, int worker, int size) : pool_(pool), worker_(worker), size_(size) {}
  ThreadPool* pool_;
  int worker_;
  int size_;                 // 1 for a nested (inline) team
  std::uint32_t level_ = 0;  // number of levels this participant has entered
};

class ThreadPool {
 public:
  explicit ThreadPool(const ThreadPoolOptions& opts = {});
  ~ThreadPool();
  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  int num_threads() const { return n_; }
  const ThreadPoolOptions& options() const { return opts_; }

  // Per-participant scratch, valid for worker in [0, num_threads()).
  std::span<std::byte> scratch(int worker) const {
    return {scratch_.get() + std::size_t(worker) * scratch_stride_, opts_.scratch_bytes};
  }
  template <class T>
  T* scratch_as(int worker) const {
    return reinterpret_cast<T*>(scratch_.get() + std::size_t(worker) * scratch_stride_);
  }
  // Reallocates the scratch (zero-filled). Not thread-safe with respect to running calls; setup only.
  void resize_scratch(std::size_t bytes);

  // Default grain for n indices: about 8 chunks per participant, at least 1.
  std::size_t auto_grain(std::size_t n) const {
    const std::size_t g = n / (std::size_t(n_) * 8);
    return g ? g : 1;
  }

  template <class F>
  void parallel_for(std::size_t begin, std::size_t end, std::size_t grain, F&& body);

  template <class F>
  void team(F&& body);

  // Index of the calling thread within this pool if it is currently a participant of a call, else -1.
  int current_worker() const;

  // QoS class of the pool's own threads (participants 1..N-1; the caller's QoS is never changed). Each worker
  // applies a change on its own thread the next time it joins a call, so it takes effect from the next
  // parallel_for / team on (the GUI switches performance profiles between solve batches). Thread-safe; an
  // unchanged class costs one relaxed load per join. Linux: a lowered thread cannot go back up
  // (current_thread_below_base_priority), so a change to a higher class makes the next call replace the
  // workers with fresh ones (start_thread_at_base_priority) before it starts.
  void set_qos(ThreadQos qos);
  ThreadQos qos() const { return ThreadQos(qos_.v.load(std::memory_order_relaxed)); }

 private:
  friend class Team;
  template <class Fn>
  static void chunk_trampoline(void* ctx, std::size_t b, std::size_t e, int w);
  template <class Fn>
  static void team_trampoline(void* ctx, std::size_t rank, std::size_t, int w);

  void run(detail::ChunkFn fn, void* ctx, std::size_t begin, std::size_t end, std::size_t grain, bool team);
  void participate(int worker);
  void worker_main(int worker);
  void start_workers();  // threads_ for participants 1..n_-1 (on failure: stops the started ones, rethrows)
  void stop_workers() noexcept;
  void record_error(bool team) noexcept;
  void team_barrier();
  // Team levels. Level l claims chunks from loop_slot_[l & 1] with fetch_add. A participant registers in
  // loop_inflight_[l & 1] before claiming and only claims if level l is still current; the slot is reset
  // for level l + 2 only once nobody is registered on it, so a late participant can never take a chunk of
  // a later level.
  bool team_enter(std::uint32_t level);
  void team_leave(std::uint32_t level) {
    loop_inflight_[level & 1].v.fetch_sub(1, std::memory_order_release);
  }
  bool team_claim(std::uint32_t level, std::size_t nchunks, std::size_t& chunk) {
    if (broken_.v.load(std::memory_order_relaxed)) return false;
    chunk = std::size_t(loop_slot_[level & 1].v.fetch_add(1, std::memory_order_relaxed));
    return chunk < nchunks;
  }
  void team_chunks_done(std::uint32_t level, std::size_t nchunks, std::size_t count);
  void team_level_wait(std::uint32_t level);

  template <class T>
  struct alignas(kCacheLine) Padded {
    T v;
  };

  ThreadPoolOptions opts_;
  int n_ = 1;
  std::vector<std::thread> threads_;
  std::unique_ptr<std::byte[], void (*)(std::byte*)> scratch_{nullptr, nullptr};
  std::size_t scratch_stride_ = 0;

  // Job descriptor, written by the master before publishing `state_` (release) and read by participants
  // after observing it (acquire).
  struct alignas(kCacheLine) Job {
    detail::ChunkFn fn = nullptr;
    void* ctx = nullptr;
    std::size_t begin = 0, end = 0, grain = 1, nchunks = 0;
    bool team = false;
  } job_;

  // state_: odd = job open (workers may join), even = closed. Bumped by the master per job.
  Padded<std::atomic<std::uint32_t>> state_{0};
  Padded<std::atomic<int>> sleepers_{0};             // workers blocked in state_.wait
  Padded<std::atomic<std::size_t>> next_{0};         // next chunk (parallel_for) or team rank to claim
  Padded<std::atomic<int>> active_{0};               // workers currently inside the job
  Padded<std::atomic<bool>> master_waiting_{false};  // master blocked in active_.wait
  Padded<std::atomic<bool>> error_{false};
  std::exception_ptr eptr_;
  Padded<std::atomic<bool>> in_use_{false};
  Padded<std::atomic<bool>> stop_{false};
  // Team barrier.
  Padded<std::atomic<int>> bar_count_{0};
  Padded<std::atomic<std::uint32_t>> bar_gen_{0};
  Padded<std::atomic<int>> bar_sleepers_{0};
  Padded<std::atomic<bool>> broken_{false};
  // Team levels.
  Padded<std::atomic<std::uint64_t>> loop_slot_[2]{};
  Padded<std::atomic<int>> loop_inflight_[2]{};
  Padded<std::atomic<std::uint32_t>> loop_done_{0};   // finished chunks of the current level
  Padded<std::atomic<std::uint32_t>> loop_level_{0};  // current level (waiters block on it)
  Padded<std::atomic<int>> loop_sleepers_{0};
  Padded<std::atomic<int>> qos_{0};  // requested ThreadQos of the workers (set_qos)
  // A worker went below the base priority (Linux nice) and could not come back up by itself; respawn_:
  // replace the workers at the start of the next call (set_qos to a higher class while lowered_).
  Padded<std::atomic<bool>> lowered_{false};
  Padded<std::atomic<bool>> respawn_{false};
};

// ---------------------------------------------------------------------------------------------------------
// Template implementation
// ---------------------------------------------------------------------------------------------------------

namespace detail {
template <class Fn>
inline void call_chunk(Fn& fn, std::size_t b, std::size_t e, int w) {
  if constexpr (std::is_invocable_v<Fn&, std::size_t, std::size_t, int>) {
    fn(b, e, w);
  } else {
    static_assert(
        std::is_invocable_v<Fn&, std::size_t, int>,
        "body must be callable as body(size_t i, int worker) or body(size_t b, size_t e, int worker)");
    for (std::size_t i = b; i < e; ++i) fn(i, w);
  }
}
}  // namespace detail

template <class Fn>
void ThreadPool::chunk_trampoline(void* ctx, std::size_t b, std::size_t e, int w) {
  detail::call_chunk(*static_cast<Fn*>(ctx), b, e, w);
}

template <class Fn>
void ThreadPool::team_trampoline(void* ctx, std::size_t, std::size_t, int w) {
  auto* c = static_cast<detail::TeamCtx<Fn>*>(ctx);
  Team t(c->pool, w, c->pool->n_);
  (*c->fn)(t);
}

template <class F>
void ThreadPool::parallel_for(std::size_t begin, std::size_t end, std::size_t grain, F&& body) {
  if (end <= begin) return;
  using Fn = std::remove_reference_t<F>;
  const std::size_t n = end - begin;
  run(&chunk_trampoline<Fn>, const_cast<void*>(static_cast<const void*>(std::addressof(body))), begin, end,
      grain ? (grain < n ? grain : n) : auto_grain(n), false);
}

template <class F>
void ThreadPool::team(F&& body) {
  using Fn = std::remove_reference_t<F>;
  if (const int w = current_worker(); w >= 0) {  // nested: a team of one, inline
    Team t(this, w, 1);
    body(t);
    return;
  }
  detail::TeamCtx<Fn> ctx{this, std::addressof(body)};
  run(&team_trampoline<Fn>, &ctx, 0, std::size_t(n_), 1, true);
}

inline std::span<std::byte> Team::scratch() const { return pool_->scratch(worker_); }

template <class F>
void Team::for_each(std::size_t begin, std::size_t end, std::size_t grain, F&& body) {
  using Fn = std::remove_reference_t<F>;
  if (size_ == 1) {
    if (end > begin) detail::call_chunk(body, begin, end, worker_);
    return;
  }
  const std::uint32_t level = level_++;
  const std::size_t n = end > begin ? end - begin : 0;
  if (n) grain = grain ? (grain < n ? grain : n) : pool_->auto_grain(n);  // clamped: no overflow below
  // An empty level is one no-op chunk, so it completes like any other.
  const std::size_t nchunks = n ? n / grain + (n % grain != 0) : 1;
  if (nchunks > 0xFFFFFFFFu) throw std::length_error("gs::Team::for_each: more than 2^32 chunks");
  std::size_t mine = 0;
  if (pool_->team_enter(level)) {
    struct Leave {
      ThreadPool* pool;
      std::uint32_t level;
      ~Leave() { pool->team_leave(level); }
    } leave{pool_, level};
    Fn& fn = body;
    std::size_t c;
    try {
      while (pool_->team_claim(level, nchunks, c)) {
        if (n) {
          const std::size_t b = begin + c * grain;
          detail::call_chunk(fn, b, end - b > grain ? b + grain : end, worker_);
        }
        ++mine;
      }
    } catch (...) {
      // Our claimed chunks will never be reported done, so the level can never complete: break the region
      // now (records the exception as the team's error if it is the first) rather than when the exception
      // reaches the end of the body, which it may never do if the body catches it.
      pool_->record_error(true);
      throw;
    }
  }
  if (mine) pool_->team_chunks_done(level, nchunks, mine);  // one RMW per participant, not per chunk
  pool_->team_level_wait(level);
}

inline void Team::barrier() {
  if (size_ == 1) return;
  pool_->team_barrier();
}

}  // namespace gs
