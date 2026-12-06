// Progress snapshot publisher: contract C8 (docs/design/jobcore.md §4).
//
// The worker updates one api::Progress under a mutex (bumping `seq` on every change) and appends log lines.
// Readers (the facade's Job::progress, polled at 10 Hz by the UI) copy the snapshot in microseconds and
// receive only the log lines after their cursor. Log cursors are absolute line numbers; the board keeps the
// last kMaxLogLines lines, so a reader that falls further behind skips the oldest ones.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>

#include "gpusolver/api/types.hpp"

namespace gs::session {

class ProgressBoard {
 public:
  static constexpr size_t kMaxLogLines = 10000;

  // Applies `fn` to the snapshot under the lock and bumps seq. `fn` must not throw or block.
  void update(const std::function<void(api::Progress&)>& fn) noexcept;
  void append_log(std::string line) noexcept;  // also bumps seq
  // update(fn) and append_log(line) as one change (one seq): readers never see the state without its line.
  void update(const std::function<void(api::Progress&)>& fn, std::string line) noexcept;

  api::Progress snapshot(uint64_t log_cursor) const noexcept;
  // Waits until seq > after_seq or the timeout expires, then returns snapshot(log_cursor).
  api::Progress wait(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept;
  uint64_t seq() const noexcept;

 private:
  mutable std::mutex mu_;
  mutable std::condition_variable cv_;
  api::Progress p_;
  std::deque<std::string> log_;
  uint64_t log_first_ = 0;  // absolute index of log_.front()
};

}  // namespace gs::session
