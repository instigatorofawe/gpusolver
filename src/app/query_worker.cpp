#include "app/query_worker.hpp"

#include "gpusolver/api/threads.hpp"

namespace gs::app {

QueryWorker::QueryWorker() : thread_([this] { run(); }) {}

QueryWorker::~QueryWorker() {
  {
    std::lock_guard lk(mu_);
    stop_ = true;
    queue_.clear();
  }
  cv_.notify_all();
  thread_.join();
}

void QueryWorker::submit(std::function<void()> task) {
  {
    std::lock_guard lk(mu_);
    if (stop_) return;
    queue_.push_back(std::move(task));
  }
  cv_.notify_one();
}

size_t QueryWorker::pending() const {
  std::lock_guard lk(mu_);
  return queue_.size();
}

bool QueryWorker::idle() const {
  std::lock_guard lk(mu_);
  return queue_.empty() && !busy_;
}

void QueryWorker::run() {
  // G-QoS (gui.md §3.6): a plain std::thread starts at the platform default class, which on macOS is below a
  // Balanced solver (user-initiated); queries answer the user, so they run at the query class.
  gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
  for (;;) {
    std::function<void()> task;
    {
      std::unique_lock lk(mu_);
      cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
      if (stop_) return;
      task = std::move(queue_.front());
      queue_.pop_front();
      busy_ = true;
    }
    try {
      task();
    } catch (...) {
      // Tasks report through their own results; an escaped exception must not end the worker.
    }
    std::lock_guard lk(mu_);
    busy_ = false;
  }
}

UiPoster ManualPoster::poster() {
  return [this](UiTask t) {
    std::lock_guard lk(mu_);
    tasks_.push_back(std::move(t));
  };
}

size_t ManualPoster::drain() {
  size_t n = 0;
  for (;;) {
    UiTask t;
    {
      std::lock_guard lk(mu_);
      if (tasks_.empty()) return n;
      t = std::move(tasks_.front());
      tasks_.pop_front();
    }
    t();
    ++n;
  }
}

size_t ManualPoster::pending() const {
  std::lock_guard lk(mu_);
  return tasks_.size();
}

}  // namespace gs::app
