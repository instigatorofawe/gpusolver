// C3' app core: threading primitives shared by the models (gui.md §3.6 thread table).
//
//  * UiPoster: how a model hands work back to the UI thread. The Slint adapter passes
//    `[](auto f) { slint::invoke_from_event_loop(std::move(f)); }`; tests pass a ManualPoster and drain it.
//  * QueryWorker: one serial background thread for blocking Solution queries (the revision-2
//    "solverkit.query" queue). FIFO; a task that has been superseded checks its epoch against the model's
//    watermark and returns in microseconds (D7), so a burst of navigations costs one engine round trip.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace gs::app {

using UiTask = std::function<void()>;
using UiPoster = std::function<void(UiTask)>;

class QueryWorker {
 public:
  QueryWorker();
  ~QueryWorker();  // finishes the running task, drops the queued ones, joins
  QueryWorker(const QueryWorker&) = delete;
  QueryWorker& operator=(const QueryWorker&) = delete;

  void submit(std::function<void()> task);
  size_t pending() const;  // queued, not running
  bool idle() const;       // nothing queued and nothing running

 private:
  void run();
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
  bool stop_ = false, busy_ = false;
  std::thread thread_;
};

// A UiPoster for tests and headless tools: collects tasks; drain() runs them on the calling thread.
class ManualPoster {
 public:
  UiPoster poster();
  size_t drain();  // runs every queued task (including ones queued while draining); returns the count
  size_t pending() const;

 private:
  mutable std::mutex mu_;
  std::deque<UiTask> tasks_;
};

}  // namespace gs::app
