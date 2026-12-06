#include "gpusolver/thread_pool.hpp"

#include "gpusolver/platform.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>
#include <utility>

namespace gs {

namespace {

thread_local ThreadPool* tl_pool = nullptr;
thread_local int tl_worker = -1;

using platform::cpu_pause;

inline std::int64_t now_ns() { return platform::monotonic_ns(); }

// Spins until pred() holds or spin_ns elapsed. Returns pred()'s last value.
template <class Pred>
bool spin_until(Pred&& pred, std::int64_t spin_ns) {
  if (pred()) return true;
  if (spin_ns <= 0) return false;
  const std::int64_t t0 = now_ns();
  for (;;) {
    for (int i = 0; i < 32; ++i) {
      cpu_pause();
      if (pred()) return true;
    }
    if (now_ns() - t0 >= spin_ns) return false;
  }
}

void free_scratch(std::byte* p) { std::free(p); }

// Restores the calling thread's pool binding and releases the pool on scope exit.
struct MasterScope {
  ThreadPool* prev_pool;
  int prev_worker;
  std::atomic<bool>* in_use;
  ~MasterScope() {
    tl_pool = prev_pool;
    tl_worker = prev_worker;
    in_use->store(false, std::memory_order_release);
  }
};

}  // namespace

int default_thread_count() {
  const CpuTopology t = cpu_topology();
  return t.logical_cpus > 0 ? t.logical_cpus : 1;
}

ThreadPool::ThreadPool(const ThreadPoolOptions& opts) : opts_(opts) {
  n_ = opts_.num_threads > 0 ? opts_.num_threads : default_thread_count();
  opts_.num_threads = n_;
  qos_.v.store(int(opts_.qos), std::memory_order_relaxed);
  resize_scratch(opts_.scratch_bytes);
  start_workers();
}

ThreadPool::~ThreadPool() { stop_workers(); }

// Workers start at the process's base priority whatever the calling thread's class (a lowered GUI job thread
// on Linux would otherwise pass its nice value on) and then take the pool's class.
void ThreadPool::start_workers() {
  stop_.v.store(false, std::memory_order_seq_cst);
  lowered_.v.store(false, std::memory_order_relaxed);
  threads_.reserve(std::size_t(n_ - 1));
  try {
    for (int w = 1; w < n_; ++w)
      threads_.push_back(start_thread_at_base_priority([this, w] { worker_main(w); }));
  } catch (...) {  // thread creation failed: stop the ones already running
    stop_workers();
    throw;
  }
}

void ThreadPool::stop_workers() noexcept {
  stop_.v.store(true, std::memory_order_seq_cst);
  state_.v.fetch_add(2, std::memory_order_seq_cst);  // stays even (closed): new workers wait for the next job
  state_.v.notify_all();
  for (auto& t : threads_) t.join();
  threads_.clear();
}

void ThreadPool::set_qos(ThreadQos qos) {
  const int old = qos_.v.exchange(int(qos), std::memory_order_relaxed);
  if (int(qos) < old && lowered_.v.load(std::memory_order_relaxed))
    respawn_.v.store(true, std::memory_order_relaxed);
}

void ThreadPool::resize_scratch(std::size_t bytes) {
  const std::size_t stride = (bytes + kCacheLine - 1) / kCacheLine * kCacheLine;
  opts_.scratch_bytes = bytes;
  scratch_stride_ = stride;
  scratch_.reset();
  if (stride == 0) return;
  const std::size_t total = stride * std::size_t(n_);
  void* p = std::aligned_alloc(kCacheLine, total);
  if (!p) throw std::bad_alloc();
  std::memset(p, 0, total);  // also commits the pages now rather than in the first solve iteration
  scratch_ = {static_cast<std::byte*>(p), &free_scratch};
}

int ThreadPool::current_worker() const { return tl_pool == this ? tl_worker : -1; }

void ThreadPool::record_error(bool team) noexcept {
  if (!error_.v.exchange(true, std::memory_order_acq_rel)) eptr_ = std::current_exception();
  if (team) {
    broken_.v.store(true, std::memory_order_seq_cst);
    // Release everyone waiting in a barrier or for a level; they see broken_ and unwind.
    bar_gen_.v.fetch_add(1, std::memory_order_seq_cst);
    bar_gen_.v.notify_all();
    loop_level_.v.fetch_add(1, std::memory_order_seq_cst);
    loop_level_.v.notify_all();
  }
}

// Claims and runs chunks of the current job as participant `worker`.
void ThreadPool::participate(int worker) {
  const Job& j = job_;
  if (j.team) {
    const std::size_t r = next_.v.fetch_add(1, std::memory_order_relaxed);
    if (r >= j.nchunks) return;
    try {
      j.fn(j.ctx, r, r + 1, worker);
    } catch (const detail::TeamAbort&) {
    } catch (...) {
      record_error(true);
    }
    return;
  }
  for (;;) {
    if (error_.v.load(std::memory_order_relaxed)) return;
    const std::size_t c = next_.v.fetch_add(1, std::memory_order_relaxed);
    if (c >= j.nchunks) return;
    const std::size_t b = j.begin + c * j.grain;
    const std::size_t e = j.end - b > j.grain ? b + j.grain : j.end;
    try {
      j.fn(j.ctx, b, e, worker);
    } catch (...) {
      record_error(false);
    }
  }
}

void ThreadPool::worker_main(int worker) {
  int my_qos = qos_.v.load(std::memory_order_relaxed);
  set_current_thread_qos(ThreadQos(my_qos));
  if (current_thread_below_base_priority()) lowered_.v.store(true, std::memory_order_relaxed);
  char name[32];
  std::snprintf(name, sizeof name, "gs-pool-%d", worker);
  set_current_thread_name(name);
  tl_pool = this;
  tl_worker = worker;

  std::uint32_t last = 0;  // the open state this worker last joined
  for (;;) {
    std::uint32_t s = 0;
    auto ready = [&] {
      s = state_.v.load(std::memory_order_acquire);
      return ((s & 1u) && s != last) || stop_.v.load(std::memory_order_relaxed);
    };
    if (!spin_until(ready, opts_.spin_ns)) {
      for (;;) {
        sleepers_.v.fetch_add(1, std::memory_order_seq_cst);
        const std::uint32_t seen = state_.v.load(std::memory_order_seq_cst);
        const bool go = ((seen & 1u) && seen != last) || stop_.v.load(std::memory_order_seq_cst);
        if (!go) state_.v.wait(seen, std::memory_order_acquire);
        sleepers_.v.fetch_sub(1, std::memory_order_relaxed);
        if (ready()) break;
      }
    }
    if (stop_.v.load(std::memory_order_acquire)) return;
    if (const int q = qos_.v.load(std::memory_order_relaxed); q != my_qos) {  // set_qos()
      set_current_thread_qos(ThreadQos(q));
      if (current_thread_below_base_priority()) lowered_.v.store(true, std::memory_order_relaxed);
      my_qos = q;
    }

    // Join: announce first, then re-check that the job is still open. The master closes the job and then
    // waits for active_ == 0, so a worker that sees the job open here can read it until it leaves.
    active_.v.fetch_add(1, std::memory_order_seq_cst);
    const std::uint32_t now = state_.v.load(std::memory_order_seq_cst);
    if (now & 1u) {
      participate(worker);
      last = now;
    } else {
      last = s;  // closed before we joined: nothing left for us
    }
    if (active_.v.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
        master_waiting_.v.load(std::memory_order_seq_cst))
      active_.v.notify_all();
  }
}

void ThreadPool::run(detail::ChunkFn fn, void* ctx, std::size_t begin, std::size_t end, std::size_t grain,
                     bool team) {
  if (tl_pool == this) {  // nested: run inline on this participant
    fn(ctx, begin, end, tl_worker);
    return;
  }
  if (in_use_.v.exchange(true, std::memory_order_acquire))
    throw std::logic_error("gs::ThreadPool: called concurrently from two threads");
  MasterScope scope{tl_pool, tl_worker, &in_use_.v};
  tl_pool = this;
  tl_worker = 0;
  if (respawn_.v.load(std::memory_order_relaxed)) {
    // set_qos raised the class of lowered workers: replace them (no call is running; we hold in_use_).
    // If that fails the pool keeps no workers and runs everything on the calling thread.
    respawn_.v.store(false, std::memory_order_relaxed);
    stop_workers();
    try {
      start_workers();
    } catch (...) {
      n_ = 1;
    }
  }

  // parallel_for clamps grain to [1, end - begin], so this cannot overflow (or be 0).
  const std::size_t nchunks = team ? std::size_t(n_) : (end - begin) / grain + ((end - begin) % grain != 0);
  if (n_ == 1 || nchunks == 1) {
    fn(ctx, begin, team ? 1 : end, 0);
    return;
  }

  job_ = Job{fn, ctx, begin, end, grain, nchunks, team};
  next_.v.store(0, std::memory_order_relaxed);
  error_.v.store(false, std::memory_order_relaxed);
  eptr_ = nullptr;
  if (team) {
    bar_count_.v.store(n_, std::memory_order_relaxed);
    broken_.v.store(false, std::memory_order_relaxed);
    for (int p = 0; p < 2; ++p) loop_slot_[p].v.store(0, std::memory_order_relaxed);
    loop_done_.v.store(0, std::memory_order_relaxed);
    loop_level_.v.store(0, std::memory_order_relaxed);
  }
  const std::uint32_t open = state_.v.load(std::memory_order_relaxed) + 1;  // even -> odd
  state_.v.store(open, std::memory_order_seq_cst);
  if (sleepers_.v.load(std::memory_order_seq_cst) > 0) state_.v.notify_all();

  participate(0);

  // Team: every rank must be claimed (each participant runs the body once).
  if (team) {
    auto claimed = [&] {
      return next_.v.load(std::memory_order_acquire) >= nchunks || error_.v.load(std::memory_order_acquire);
    };
    while (!spin_until(claimed, opts_.spin_ns)) sched_yield();
  }

  state_.v.store(open + 1, std::memory_order_seq_cst);  // close: late workers back off
  auto idle = [&] { return active_.v.load(std::memory_order_seq_cst) == 0; };
  if (!spin_until(idle, opts_.spin_ns)) {
    master_waiting_.v.store(true, std::memory_order_seq_cst);
    for (int a; (a = active_.v.load(std::memory_order_seq_cst)) != 0;)
      active_.v.wait(a, std::memory_order_seq_cst);
    master_waiting_.v.store(false, std::memory_order_relaxed);
  }
  std::atomic_thread_fence(std::memory_order_acquire);

  if (error_.v.load(std::memory_order_relaxed)) std::rethrow_exception(std::exchange(eptr_, nullptr));
}

void ThreadPool::team_barrier() {
  // Read the generation first, then check for a break: record_error() sets broken_ before bumping the
  // generation, so either we see broken_ here or the bump releases our wait below.
  const std::uint32_t g = bar_gen_.v.load(std::memory_order_seq_cst);
  if (broken_.v.load(std::memory_order_seq_cst)) throw detail::TeamAbort{};
  if (bar_count_.v.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    bar_count_.v.store(n_, std::memory_order_relaxed);
    bar_gen_.v.fetch_add(1, std::memory_order_seq_cst);
    if (bar_sleepers_.v.load(std::memory_order_seq_cst) > 0) bar_gen_.v.notify_all();
  } else {
    auto released = [&] { return bar_gen_.v.load(std::memory_order_acquire) != g; };
    if (!spin_until(released, opts_.spin_ns)) {
      for (;;) {
        bar_sleepers_.v.fetch_add(1, std::memory_order_seq_cst);
        if (bar_gen_.v.load(std::memory_order_seq_cst) == g) bar_gen_.v.wait(g, std::memory_order_acquire);
        bar_sleepers_.v.fetch_sub(1, std::memory_order_relaxed);
        if (released()) break;
      }
    }
  }
  if (broken_.v.load(std::memory_order_acquire)) throw detail::TeamAbort{};
}

bool ThreadPool::team_enter(std::uint32_t level) {
  // Cheap pre-check: a participant that arrives after the level finished skips it without touching
  // shared counters.
  if (loop_level_.v.load(std::memory_order_acquire) != level) return false;
  // Register, then re-check (seq_cst on both sides, see team_chunks_done): either the advancer that
  // wants to recycle this slot sees our registration and waits, or we see that the level moved on.
  loop_inflight_[level & 1].v.fetch_add(1, std::memory_order_seq_cst);
  if (loop_level_.v.load(std::memory_order_seq_cst) == level) return true;
  team_leave(level);
  return false;
}

void ThreadPool::team_chunks_done(std::uint32_t level, std::size_t nchunks, std::size_t count) {
  // acq_rel: the last finisher acquires every other finisher's item writes and publishes them with the
  // level advance.
  if (loop_done_.v.fetch_add(std::uint32_t(count), std::memory_order_acq_rel) + count != nchunks) return;
  // Level `level` is complete; we are the only participant advancing it. Prepare the slot of level + 1,
  // which level - 1 used: wait until no late participant of level - 1 is still registered on it.
  loop_done_.v.store(0, std::memory_order_relaxed);
  const int next = int((level + 1) & 1);
  auto quiet = [&] {
    return loop_inflight_[next].v.load(std::memory_order_seq_cst) == 0 ||
           broken_.v.load(std::memory_order_relaxed);
  };
  while (!spin_until(quiet, opts_.spin_ns)) sched_yield();
  loop_slot_[next].v.store(0, std::memory_order_relaxed);
  // Publish (seq_cst store: also a release of the slot and done resets).
  loop_level_.v.store(level + 1, std::memory_order_seq_cst);
  if (loop_sleepers_.v.load(std::memory_order_seq_cst) > 0) loop_level_.v.notify_all();
}

void ThreadPool::team_level_wait(std::uint32_t level) {
  auto done = [&] {
    return loop_level_.v.load(std::memory_order_acquire) != level ||
           broken_.v.load(std::memory_order_relaxed);
  };
  if (!spin_until(done, opts_.spin_ns)) {
    for (;;) {
      loop_sleepers_.v.fetch_add(1, std::memory_order_seq_cst);
      const std::uint32_t v = loop_level_.v.load(std::memory_order_seq_cst);
      if (v == level && !broken_.v.load(std::memory_order_seq_cst))
        loop_level_.v.wait(v, std::memory_order_acquire);
      loop_sleepers_.v.fetch_sub(1, std::memory_order_relaxed);
      if (done()) break;
    }
  }
  if (broken_.v.load(std::memory_order_acquire)) throw detail::TeamAbort{};
}

}  // namespace gs
