// C3' app core (U15, D8): LRU NodeCache keyed by canonical path under an invalidation generation
// (source / iteration / values_iteration / lock changes). Shared safely between the UI thread (lookup,
// invalidate) and QueryWorker (insert on fetch and background prefetch). Toolkit-free.
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::app {

struct CachedNode {
  std::shared_ptr<const gs::api::NavResult> nav;
  uint32_t fields = 0;
  bool has_react = false;
  std::vector<std::shared_ptr<const gs::api::NodeView>> react_children;
};

class NodeCache {
 public:
  explicit NodeCache(size_t capacity = 128);

  // Look up `path` under the current generation. Returns a hit only when cached `fields` is a superset
  // of `required_fields` and (!require_react || entry.has_react).
  std::optional<CachedNode> get(const std::string& path, uint32_t required_fields, bool require_react = false);

  // Returns true if `path` is already cached under `gen` with at least `required_fields` (no LRU touch,
  // no stats bump; used by prefetch to skip already-warm entries).
  bool contains(uint64_t gen, const std::string& path, uint32_t required_fields) const;

  // Returns the cached field bitmask for `path` under the current generation, or 0 if not cached.
  // Used on a cache miss so re-queries monotonically accumulate fields instead of oscillating between
  // incomparable field sets (e.g. kEquity vs kActionValues).
  uint32_t cached_fields(const std::string& path) const;

  // Store `entry` under `gen`. Ignored if `gen` is older than the current generation.
  void put(uint64_t gen, const std::string& path, CachedNode entry);

  // Drop all cached entries and advance the generation (source change, iteration / values_iteration / lock change).
  uint64_t invalidate();

  uint64_t generation() const;
  size_t size() const;
  size_t capacity() const { return capacity_; }
  uint64_t hits() const;
  uint64_t misses() const;

 private:
  struct Item {
    std::string path;
    CachedNode entry;
  };
  const size_t capacity_;
  mutable std::mutex mu_;
  uint64_t gen_ = 1;
  std::list<Item> lru_;  // front = MRU, back = LRU
  std::unordered_map<std::string, std::list<Item>::iterator> index_;
  uint64_t hits_ = 0;
  uint64_t misses_ = 0;
};

}  // namespace gs::app
