#include "app/node_cache.hpp"

#include <algorithm>

namespace gs::app {

NodeCache::NodeCache(size_t capacity) : capacity_(std::max<size_t>(1, capacity)) {}

std::optional<CachedNode> NodeCache::get(const std::string& path, uint32_t required_fields, bool require_react) {
  std::lock_guard lk(mu_);
  const auto it = index_.find(path);
  if (it == index_.end()) {
    ++misses_;
    return std::nullopt;
  }
  const CachedNode& e = it->second->entry;
  if (!e.nav || (required_fields & ~e.fields) != 0 || (require_react && !e.has_react)) {
    ++misses_;
    return std::nullopt;
  }
  lru_.splice(lru_.begin(), lru_, it->second);
  ++hits_;
  return e;
}

bool NodeCache::contains(uint64_t gen, const std::string& path, uint32_t required_fields) const {
  std::lock_guard lk(mu_);
  if (gen != gen_) return false;
  const auto it = index_.find(path);
  if (it == index_.end()) return false;
  const CachedNode& e = it->second->entry;
  return e.nav && (required_fields & ~e.fields) == 0;
}

uint32_t NodeCache::cached_fields(const std::string& path) const {
  std::lock_guard lk(mu_);
  const auto it = index_.find(path);
  if (it == index_.end() || !it->second->entry.nav) return 0;
  return it->second->entry.fields;
}

void NodeCache::put(uint64_t gen, const std::string& path, CachedNode entry) {
  if (!entry.nav) return;
  std::lock_guard lk(mu_);
  if (gen != gen_) return;
  const auto it = index_.find(path);
  if (it != index_.end()) {
    CachedNode& cur = it->second->entry;
    // Preserve Strategy+React child data if the existing entry already had it under the same generation.
    if (!entry.has_react && cur.has_react) {
      entry.has_react = true;
      entry.react_children = std::move(cur.react_children);
    }
    // Keep the existing entry only when the new entry is a strict subset of its fields;
    // otherwise replace `cur` so newly fetched fields (e.g. kActionValues vs kEquity) are never dropped.
    const bool new_has_extra = (entry.fields & ~cur.fields) != 0;
    const bool new_is_superset = (cur.fields & ~entry.fields) == 0;
    if (new_is_superset || new_has_extra) {
      cur = std::move(entry);
    } else if (entry.has_react && !cur.has_react) {
      cur.has_react = true;
      cur.react_children = std::move(entry.react_children);
    }
    lru_.splice(lru_.begin(), lru_, it->second);
    return;
  }
  lru_.push_front(Item{path, std::move(entry)});
  index_[lru_.front().path] = lru_.begin();
  while (lru_.size() > capacity_) {
    index_.erase(lru_.back().path);
    lru_.pop_back();
  }
}

uint64_t NodeCache::invalidate() {
  std::lock_guard lk(mu_);
  lru_.clear();
  index_.clear();
  return ++gen_;
}

uint64_t NodeCache::generation() const {
  std::lock_guard lk(mu_);
  return gen_;
}

size_t NodeCache::size() const {
  std::lock_guard lk(mu_);
  return lru_.size();
}

uint64_t NodeCache::hits() const {
  std::lock_guard lk(mu_);
  return hits_;
}

uint64_t NodeCache::misses() const {
  std::lock_guard lk(mu_);
  return misses_;
}

}  // namespace gs::app
