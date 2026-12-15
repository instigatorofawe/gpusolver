// TR2 (docs/design/trainer.md §5.4, §7.2): background prefetching loader with a bounded LRU cache.
#include "practice/prefetch.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "practice/lean_reader.hpp"

namespace gs::practice {

namespace {

std::shared_ptr<Source> default_source_loader(const std::string& path, api::Status& out) {
  if (can_open_lean(path)) {
    return open_lean_source(path, out);
  }
  out = {api::Code::kUnsupported, "file is not supported by lean reader", path};
  return nullptr;
}

}  // namespace

struct PrefetchLoader::Impl {
  struct InFlight {
    bool done = false;
    bool from_prefetch = false;
    std::shared_ptr<Source> source;
    api::Status status;
  };

  size_t capacity = 4;
  SourceLoaderFn loader;

  mutable std::mutex mu;
  std::condition_variable cv_work;
  std::condition_variable cv_done;
  bool stop = false;
  uint64_t evict_epoch = 0;

  std::list<std::pair<std::string, std::shared_ptr<Source>>> lru;
  std::unordered_map<std::string, decltype(lru)::iterator> cache_map;
  // Actively loading paths only; queued-but-unstarted paths live in `queue`/`queued_set` so get()
  // can promote and load a queued path immediately without head-of-line blocking behind a slow worker.
  std::unordered_map<std::string, std::shared_ptr<InFlight>> inflight;
  std::deque<std::string> queue;
  std::unordered_set<std::string> queued_set;

  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t prefetches = 0;

  std::thread worker;

  Impl(size_t cap, SourceLoaderFn fn)
      : capacity(std::max<size_t>(1, cap)), loader(fn ? std::move(fn) : SourceLoaderFn(default_source_loader)) {
    worker = std::thread([this] { worker_loop(); });
  }

  ~Impl() {
    {
      std::lock_guard<std::mutex> lk(mu);
      stop = true;
      queue.clear();
      queued_set.clear();
    }
    cv_work.notify_all();
    cv_done.notify_all();
    if (worker.joinable()) worker.join();
  }

  void insert_lru_locked(const std::string& path, const std::shared_ptr<Source>& src) noexcept {
    if (!src) return;
    try {
      if (auto it = cache_map.find(path); it != cache_map.end()) {
        it->second->second = src;
        lru.splice(lru.begin(), lru, it->second);
        return;
      }
      while (lru.size() >= capacity) {
        cache_map.erase(lru.back().first);
        lru.pop_back();
      }
      lru.emplace_front(path, src);
      try {
        cache_map[path] = lru.begin();
      } catch (...) {
        lru.pop_front();
        throw;
      }
    } catch (const std::bad_alloc&) {
      // Best-effort cache insertion; callers still receive `src` and waiters are never deadlocked.
    }
  }

  std::shared_ptr<Source> invoke_loader(const std::string& path, api::Status& out) const {
    out = {};
    try {
      std::shared_ptr<Source> src = loader(path, out);
      if (!src && out.ok()) {
        out = {api::Code::kInternal, "loader returned null source", path};
      }
      return src;
    } catch (const std::bad_alloc&) {
      out = {api::Code::kOutOfMemory, "out of memory loading " + path, path};
    } catch (const std::exception& e) {
      out = {api::Code::kInternal, e.what(), path};
    } catch (...) {
      out = {api::Code::kInternal, "unknown error loading " + path, path};
    }
    return nullptr;
  }

  void worker_loop() {
    std::unique_lock<std::mutex> lk(mu);
    for (;;) {
      cv_work.wait(lk, [&] { return stop || !queue.empty(); });
      if (stop) break;
      std::string path = std::move(queue.front());
      queue.pop_front();
      queued_set.erase(path);

      if (cache_map.find(path) != cache_map.end() || inflight.find(path) != inflight.end()) {
        continue;
      }

      std::shared_ptr<InFlight> slot;
      try {
        slot = std::make_shared<InFlight>();
        slot->from_prefetch = true;
        inflight.emplace(path, slot);
      } catch (const std::bad_alloc&) {
        continue;
      }
      const uint64_t epoch = evict_epoch;
      lk.unlock();

      api::Status st;
      std::shared_ptr<Source> src = invoke_loader(path, st);

      lk.lock();
      slot->source = src;
      slot->status = std::move(st);
      slot->done = true;
      auto cur = inflight.find(path);
      if (cur != inflight.end() && cur->second == slot) {
        inflight.erase(cur);
      }
      if (src && slot->status.ok() && !stop && epoch == evict_epoch) {
        insert_lru_locked(path, src);
      }
      cv_done.notify_all();
    }
  }
};

PrefetchLoader::PrefetchLoader(size_t capacity, SourceLoaderFn loader)
    : impl_(std::make_unique<Impl>(capacity, std::move(loader))) {}

PrefetchLoader::~PrefetchLoader() = default;

void PrefetchLoader::prefetch(const std::string& path) {
  if (path.empty()) return;
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (impl_->stop) return;
  if (impl_->cache_map.find(path) != impl_->cache_map.end()) return;
  if (impl_->inflight.find(path) != impl_->inflight.end()) return;
  if (impl_->queued_set.find(path) != impl_->queued_set.end()) return;
  if (impl_->queue.size() >= impl_->capacity * 2) return;
  impl_->queue.push_back(path);
  try {
    impl_->queued_set.insert(path);
  } catch (...) {
    impl_->queue.pop_back();
    throw;
  }
  ++impl_->prefetches;
  impl_->cv_work.notify_one();
}

std::shared_ptr<Source> PrefetchLoader::get(const std::string& path, api::Status& out) {
  out = {};
  if (path.empty()) {
    out = {api::Code::kInvalidArgument, "path is empty", ""};
    return nullptr;
  }

  std::unique_lock<std::mutex> lk(impl_->mu);

  // 1. Check LRU cache.
  if (auto cit = impl_->cache_map.find(path); cit != impl_->cache_map.end()) {
    impl_->lru.splice(impl_->lru.begin(), impl_->lru, cit->second);
    ++impl_->hits;
    return cit->second->second;
  }

  // 2. Join any actively loading in-flight load (prefetch or concurrent get) instead of double-loading.
  if (auto iit = impl_->inflight.find(path); iit != impl_->inflight.end()) {
    std::shared_ptr<Impl::InFlight> slot = iit->second;
    impl_->cv_done.wait(lk, [&] { return slot->done || impl_->stop; });
    if (slot->source && slot->status.ok()) {
      ++impl_->hits;
      if (auto cit = impl_->cache_map.find(path); cit != impl_->cache_map.end()) {
        impl_->lru.splice(impl_->lru.begin(), impl_->lru, cit->second);
      }
      out = slot->status;
      return slot->source;
    }
    ++impl_->misses;
    if (!slot->status.ok()) {
      out = slot->status;
    } else if (impl_->stop) {
      out = {api::Code::kCancelled, "prefetch loader stopped", path};
    } else {
      out = {api::Code::kInternal, "loader returned null source", path};
    }
    return nullptr;
  }

  // 3. If queued-but-unstarted, remove from the prefetch queue so get() loads immediately without
  // head-of-line blocking behind a slow background load.
  if (impl_->queued_set.erase(path) > 0) {
    if (auto qit = std::find(impl_->queue.begin(), impl_->queue.end(), path); qit != impl_->queue.end()) {
      impl_->queue.erase(qit);
    }
  }

  // 4. Cache miss: claim active in-flight slot and load synchronously outside the lock.
  ++impl_->misses;
  auto slot = std::make_shared<Impl::InFlight>();
  slot->from_prefetch = false;
  impl_->inflight.emplace(path, slot);
  const uint64_t epoch = impl_->evict_epoch;
  lk.unlock();

  api::Status st;
  std::shared_ptr<Source> src = impl_->invoke_loader(path, st);

  lk.lock();
  slot->source = src;
  try {
    slot->status = st;
  } catch (...) {
    slot->status.code = st.code;
  }
  slot->done = true;
  if (auto cur = impl_->inflight.find(path); cur != impl_->inflight.end() && cur->second == slot) {
    impl_->inflight.erase(cur);
  }
  if (src && st.ok() && !impl_->stop && epoch == impl_->evict_epoch) {
    impl_->insert_lru_locked(path, src);
  }
  impl_->cv_done.notify_all();
  out = std::move(st);
  return src;
}

void PrefetchLoader::evict_all() {
  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    ++impl_->evict_epoch;
    impl_->cache_map.clear();
    impl_->lru.clear();
    impl_->queue.clear();
    impl_->queued_set.clear();
    // Erase active pre-eviction entries from `inflight` so post-eviction get() calls reload fresh data,
    // while each shared_ptr<InFlight> stays alive for any existing waiter and its running loader.
    impl_->inflight.clear();
  }
  impl_->cv_done.notify_all();
}

PrefetchStats PrefetchLoader::stats() const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  PrefetchStats s;
  s.hits = impl_->hits;
  s.misses = impl_->misses;
  s.prefetches = impl_->prefetches;
  s.cached_sources = impl_->lru.size();
  return s;
}

}  // namespace gs::practice
