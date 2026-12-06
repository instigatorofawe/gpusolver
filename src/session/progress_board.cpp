#include "session/progress_board.hpp"

#include <algorithm>
#include <chrono>

namespace gs::session {

void ProgressBoard::update(const std::function<void(api::Progress&)>& fn) noexcept {
  {
    std::lock_guard lk(mu_);
    try {
      fn(p_);
    } catch (...) {
    }
    ++p_.seq;
  }
  cv_.notify_all();
}

void ProgressBoard::append_log(std::string line) noexcept { update(nullptr, std::move(line)); }

void ProgressBoard::update(const std::function<void(api::Progress&)>& fn, std::string line) noexcept {
  {
    std::lock_guard lk(mu_);
    if (fn) {
      try {
        fn(p_);
      } catch (...) {
      }
    }
    try {
      log_.push_back(std::move(line));
    } catch (...) {
      if (!fn) return;
    }
    while (log_.size() > kMaxLogLines) {
      log_.pop_front();
      ++log_first_;
    }
    ++p_.seq;
  }
  cv_.notify_all();
}

api::Progress ProgressBoard::snapshot(uint64_t log_cursor) const noexcept {
  std::lock_guard lk(mu_);
  api::Progress out;
  try {
    out = p_;
    out.log.clear();
    const uint64_t end = log_first_ + log_.size();
    for (uint64_t i = std::max(log_cursor, log_first_); i < end; ++i) out.log.push_back(log_[size_t(i - log_first_)]);
    out.log_cursor = end;
  } catch (...) {
    out = {};
    out.error = {api::Code::kOutOfMemory, "progress snapshot allocation failed", ""};
  }
  return out;
}

api::Progress ProgressBoard::wait(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept {
  {
    std::unique_lock lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(std::max(0, timeout_ms)), [&] { return p_.seq > after_seq; });
  }
  return snapshot(log_cursor);
}

uint64_t ProgressBoard::seq() const noexcept {
  std::lock_guard lk(mu_);
  return p_.seq;
}

}  // namespace gs::session
