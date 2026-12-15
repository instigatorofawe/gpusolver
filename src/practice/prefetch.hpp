// TR2 (docs/design/trainer.md §5.4, §7.2): background prefetching loader with a bounded LRU cache for
// flop-set postflop drills and end-to-end exact flop lookups.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "gpusolver/api/types.hpp"
#include "practice/source.hpp"

namespace gs::practice {

struct PrefetchStats {
  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t prefetches = 0;
  size_t cached_sources = 0;
};

using SourceLoaderFn = std::function<std::shared_ptr<Source>(const std::string& path, api::Status& out)>;

class PrefetchLoader {
 public:
  explicit PrefetchLoader(size_t capacity = 4, SourceLoaderFn loader = {});
  ~PrefetchLoader();
  PrefetchLoader(const PrefetchLoader&) = delete;
  PrefetchLoader& operator=(const PrefetchLoader&) = delete;

  // Enqueues `path` for asynchronous background loading if not already cached or in flight.
  void prefetch(const std::string& path);

  // Returns the loaded Source for `path` (from cache, waiting for an in-flight prefetch, or loading synchronously).
  std::shared_ptr<Source> get(const std::string& path, api::Status& out);

  // Clears all cached entries.
  void evict_all();

  PrefetchStats stats() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs::practice
