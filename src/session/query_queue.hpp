// Query queue with a cancellation watermark: contract C8 (docs/design/jobcore.md §3, gui.md D7).
//
// Facade threads submit queries (blocking); the worker runs them at its next batch boundary, all pending
// queries together (drain()). Cancellation is a monotonic watermark: every query whose epoch is below it
// returns kCancelled at once, whether it is already waiting (it is woken), or submitted later (it is never
// queued). Epoch 0 is never cancelled. A query the worker has already started runs to completion.
//
// Inline mode (no worker, e.g. a Solution loaded from a file, or a job that is not running): submit() runs
// the work on the caller's thread, serialized with other inline queries, still honouring the watermark.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

#include "gpusolver/api/types.hpp"

namespace gs::session {

class QueryQueue {
 public:
  using Work = std::function<void()>;  // runs on the worker (or inline); writes its own result

  QueryQueue() = default;
  QueryQueue(const QueryQueue&) = delete;
  QueryQueue& operator=(const QueryQueue&) = delete;
  ~QueryQueue();

  // Blocks until `work` ran (kOk; kInternal if it threw), or the query was cancelled (kCancelled), or the
  // queue was closed (the close code, e.g. kStale). Thread-safe.
  api::Code submit(uint64_t epoch, Work work) noexcept;

  void cancel_before(uint64_t epoch) noexcept;  // monotonic; lower values are ignored
  uint64_t watermark() const noexcept;

  // Worker side. Runs every pending, non-cancelled query in FIFO order; returns how many ran. Queries
  // submitted while draining wait for the next drain.
  size_t drain() noexcept;
  bool has_pending() const noexcept;
  size_t pending() const noexcept;
  // Called (outside the lock) whenever a query is queued, to wake the worker.
  void set_notify(std::function<void()> fn) noexcept;

  void set_inline(bool on) noexcept;  // switching to inline first drains what is queued
  bool is_inline() const noexcept;

  // Fails every pending and future query with `code` until reopen().
  void close(api::Code code = api::Code::kStale) noexcept;
  void reopen() noexcept;

 private:
  struct Entry {
    uint64_t epoch = 0;
    Work work;
    bool done = false;
    api::Code result = api::Code::kOk;
  };
  static bool below(uint64_t epoch, uint64_t watermark) { return epoch != 0 && epoch < watermark; }
  void run_entry(Entry& e) noexcept;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<Entry>> pending_;
  uint64_t watermark_ = 0;
  bool inline_ = false;
  bool closed_ = false;
  api::Code close_code_ = api::Code::kStale;
  std::function<void()> notify_;
  std::mutex inline_mu_;  // serializes inline work
};

}  // namespace gs::session
