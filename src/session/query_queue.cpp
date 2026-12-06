#include "session/query_queue.hpp"

#include <algorithm>
#include <utility>

namespace gs::session {

QueryQueue::~QueryQueue() { close(api::Code::kStale); }

void QueryQueue::run_entry(Entry& e) noexcept {
  try {
    e.work();
    e.result = api::Code::kOk;
  } catch (...) {
    e.result = api::Code::kInternal;
  }
}

api::Code QueryQueue::submit(uint64_t epoch, Work work) noexcept {
  try {
    std::unique_lock lk(mu_);
    if (closed_) return close_code_;
    if (below(epoch, watermark_)) return api::Code::kCancelled;
    if (inline_) {
      lk.unlock();
      std::lock_guard serial(inline_mu_);
      {
        std::lock_guard again(mu_);  // a cancel or close may have arrived while waiting for the serial lock
        if (closed_) return close_code_;
        if (below(epoch, watermark_)) return api::Code::kCancelled;
      }
      Entry e{epoch, std::move(work)};
      run_entry(e);
      return e.result;
    }
    auto e = std::make_shared<Entry>();
    e->epoch = epoch;
    e->work = std::move(work);
    pending_.push_back(e);
    auto notify = notify_;
    lk.unlock();
    if (notify) notify();
    lk.lock();
    cv_.wait(lk, [&] { return e->done; });
    return e->result;
  } catch (...) {
    return api::Code::kInternal;  // allocation failure
  }
}

void QueryQueue::cancel_before(uint64_t epoch) noexcept {
  std::lock_guard lk(mu_);
  if (epoch <= watermark_) return;
  watermark_ = epoch;
  bool any = false;
  for (auto it = pending_.begin(); it != pending_.end();) {
    if (below((*it)->epoch, watermark_)) {
      (*it)->done = true;
      (*it)->result = api::Code::kCancelled;
      it = pending_.erase(it);
      any = true;
    } else {
      ++it;
    }
  }
  if (any) cv_.notify_all();
}

uint64_t QueryQueue::watermark() const noexcept {
  std::lock_guard lk(mu_);
  return watermark_;
}

size_t QueryQueue::drain() noexcept {
  std::unique_lock lk(mu_);
  std::deque<std::shared_ptr<Entry>> batch;
  batch.swap(pending_);
  size_t ran = 0;
  for (auto& e : batch) {
    if (e->done) continue;
    if (below(e->epoch, watermark_)) {
      e->done = true;
      e->result = api::Code::kCancelled;
      cv_.notify_all();
      continue;
    }
    lk.unlock();
    run_entry(*e);
    ++ran;
    lk.lock();
    e->done = true;
    cv_.notify_all();
  }
  return ran;
}

bool QueryQueue::has_pending() const noexcept {
  std::lock_guard lk(mu_);
  return !pending_.empty();
}

size_t QueryQueue::pending() const noexcept {
  std::lock_guard lk(mu_);
  return pending_.size();
}

void QueryQueue::set_notify(std::function<void()> fn) noexcept {
  std::lock_guard lk(mu_);
  notify_ = std::move(fn);
}

void QueryQueue::set_inline(bool on) noexcept {
  {
    std::lock_guard lk(mu_);
    inline_ = on;
  }
  if (on) drain();
}

bool QueryQueue::is_inline() const noexcept {
  std::lock_guard lk(mu_);
  return inline_;
}

void QueryQueue::close(api::Code code) noexcept {
  std::lock_guard lk(mu_);
  closed_ = true;
  close_code_ = code;
  for (auto& e : pending_) {
    e->done = true;
    e->result = code;
  }
  pending_.clear();
  cv_.notify_all();
}

void QueryQueue::reopen() noexcept {
  std::lock_guard lk(mu_);
  closed_ = false;
}

}  // namespace gs::session
