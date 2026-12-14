#include "app/hand_table_model.hpp"

#include <algorithm>
#include <unordered_set>

namespace gs::app {

using gs::api::Code;
using gs::api::HandTablePage;
using gs::api::HandTableQuery;
using gs::api::HandTableRow;

namespace {

bool under(const std::string& key, const std::string& parent) {
  return key.size() > parent.size() && key.compare(0, parent.size(), parent) == 0 &&
         key[parent.size()] == '/';
}

}  // namespace

HandTableModel::HandTableModel() { reset(); }

void HandTableModel::reset() {
  levels_.clear();
  expanded_.clear();
  flat_.clear();
  inflight_.clear();
  refresh_queue_.clear();
  ++generation_;
  expand_all_ = false;
  status_.clear();
  changes_.clear();
  changes_.push_back({HandTableChange::Kind::kReset, 0, 0});
  level("", 0);
}

void HandTableModel::set_context(const HandTableContext& c) {
  if (c == ctx_) return;
  ctx_ = c;
  reset();
}

void HandTableModel::set_settings(const HandTableSettings& s) {
  if (s == set_) return;
  set_ = s;
  reset();
}

void HandTableModel::set_values_stamp(uint64_t stamp, bool solving) {
  if (stamp == stamp_) {
    if (frozen_ && !solving) unfreeze();
    return;
  }
  stamp_ = stamp;
  frozen_ = solving;
  for (auto& [w, l] : levels_) {
    l.failed.clear();
    if (!l.known) continue;
    if (frozen_) {
      queue_refresh(w);
    } else {
      // Pages reload as they are needed; the old rows show until then.
      l.stale.insert(l.loaded.begin(), l.loaded.end());
      l.loaded.clear();
    }
  }
}

void HandTableModel::unfreeze() {
  if (!frozen_) return;
  frozen_ = false;
  refresh_queue_.clear();
  for (auto& [w, l] : levels_) {
    l.failed.clear();
    if (!l.known) continue;
    l.stale.insert(l.loaded.begin(), l.loaded.end());
    l.loaded.clear();
  }
}

void HandTableModel::queue_refresh(const std::string& within) {
  for (const auto& [w, f] : refresh_queue_)
    if (w == within) return;
  refresh_queue_.emplace_back(within, true);
}

HandTableModel::Level& HandTableModel::level(const std::string& within, int depth) {
  auto [it, inserted] = levels_.try_emplace(within);
  if (inserted) {
    it->second.within = within;
    it->second.depth = depth;
  }
  return it->second;
}

HandTableModel::Level* HandTableModel::find_level(const std::string& within) {
  const auto it = levels_.find(within);
  return it == levels_.end() ? nullptr : &it->second;
}

bool HandTableModel::can_expand(const Level& l, uint32_t i) const {
  return size_t(l.depth) + 1 < set_.chain.size() && i < l.rows.size() && l.rows[i].has_value();
}

void HandTableModel::walk(Level& l, std::vector<Flat>& out) {
  if (!l.known) return;
  for (uint32_t j = 0; j < l.rows.size(); ++j) {
    out.push_back({&l, j});
    if (!can_expand(l, j)) continue;
    const std::string& key = l.rows[j]->key;
    if (!expanded_.count(key)) continue;
    if (Level* c = find_level(key)) walk(*c, out);
  }
}

void HandTableModel::rebuild(std::set<std::pair<const Level*, uint32_t>> dirty) {
  std::vector<Flat> now;
  walk(level("", 0), now);
  const bool reset_pending = !changes_.empty() && changes_.front().kind == HandTableChange::Kind::kReset;
  if (!reset_pending) {
    auto same = [](const Flat& a, const Flat& b) { return a.level == b.level && a.index == b.index; };
    size_t p = 0;
    while (p < flat_.size() && p < now.size() && same(flat_[p], now[p])) ++p;
    size_t s = 0;
    while (s < flat_.size() - p && s < now.size() - p &&
           same(flat_[flat_.size() - 1 - s], now[now.size() - 1 - s]))
      ++s;
    const int removed = int(flat_.size() - p - s), inserted = int(now.size() - p - s);
    if (removed > 0) changes_.push_back({HandTableChange::Kind::kRemoved, int(p), removed});
    if (inserted > 0) changes_.push_back({HandTableChange::Kind::kInserted, int(p), inserted});
    // Rows outside the replaced block whose data arrived: changed, as ranges.
    int run_start = -1, run_len = 0;
    auto flush = [&] {
      if (run_len > 0) changes_.push_back({HandTableChange::Kind::kChanged, run_start, run_len});
      run_start = -1, run_len = 0;
    };
    for (size_t i = 0; i < now.size(); ++i) {
      const bool in_block = i >= p && i < p + size_t(inserted);
      const bool d = !in_block && dirty.count({now[i].level, now[i].index});
      if (d) {
        if (run_start >= 0 && size_t(run_start + run_len) == i) {
          ++run_len;
        } else {
          flush();
          run_start = int(i), run_len = 1;
        }
      }
    }
    flush();
  }
  flat_ = std::move(now);
}

HandTableVisibleRow HandTableModel::row(int i) const {
  HandTableVisibleRow v;
  if (i < 0 || size_t(i) >= flat_.size()) return v;
  const Flat& f = flat_[size_t(i)];
  v.depth = f.level->depth;
  const auto& r = f.level->rows[f.index];
  v.loaded = r.has_value();
  v.row = r ? &*r : nullptr;
  v.expandable = can_expand(*f.level, f.index);
  v.expanded = v.expandable && expanded_.count(r->key) > 0;
  return v;
}

int HandTableModel::find(const std::string& key) const {
  for (size_t i = 0; i < flat_.size(); ++i) {
    const auto& r = flat_[i].level->rows[flat_[i].index];
    if (r && r->key == key) return int(i);
  }
  return -1;
}

int HandTableModel::parent_row(int i) const {
  if (i <= 0 || size_t(i) >= flat_.size()) return -1;
  const int d = flat_[size_t(i)].level->depth;
  if (d <= 0) return -1;
  for (int j = i - 1; j >= 0; --j)
    if (flat_[size_t(j)].level->depth == d - 1) return j;
  return -1;
}

bool HandTableModel::expand(int i) {
  if (i < 0 || size_t(i) >= flat_.size()) return false;
  const Flat f = flat_[size_t(i)];
  if (!can_expand(*f.level, f.index)) return false;
  const std::string key = f.level->rows[f.index]->key;
  if (!expanded_.insert(key).second) return false;
  level(key, f.level->depth + 1);
  rebuild();
  return true;
}

bool HandTableModel::collapse(int i) {
  if (i < 0 || size_t(i) >= flat_.size()) return false;
  const Flat f = flat_[size_t(i)];
  const auto& r = f.level->rows[f.index];
  if (!r || !expanded_.erase(r->key)) return false;
  if (Level* c = find_level(r->key); c && !c->known && c->pending.empty()) levels_.erase(r->key);
  expand_all_ = false;
  rebuild();
  return true;
}

void HandTableModel::expand_all() {
  expand_all_ = true;
  status_.clear();
  expand_all_step();
  rebuild();
}

void HandTableModel::collapse_all() {
  expanded_.clear();
  expand_all_ = false;
  status_.clear();
  rebuild();
}

uint64_t HandTableModel::count(const Level& l) const {
  if (!l.known) return 0;
  uint64_t n = l.rows.size();
  for (uint32_t j = 0; j < l.rows.size(); ++j) {
    if (!can_expand(l, j) || !expanded_.count(l.rows[j]->key)) continue;
    if (const auto it = levels_.find(l.rows[j]->key); it != levels_.end()) n += count(it->second);
  }
  return n;
}

// Level by level, in row order: a row expands once its child count is known and fits. The rows of the level
// load first (wanted() asks for every page above the last level while expand-all runs); child counts come
// from the row (`hand` children: one row per hand) or from a probe of the child's first page. Waits (returns
// with expand_all_ set) while a row or a count is missing; a later delivery resumes it.
void HandTableModel::expand_all_step() {
  if (!expand_all_) return;
  Level& top = level("", 0);
  if (!top.known) return;
  const size_t levels = set_.chain.size();
  for (size_t d = 0; d + 1 < levels; ++d) {
    std::vector<Flat> now;
    walk(top, now);
    uint64_t visible = count(top);
    bool blocked = false;
    int probes = 0;
    for (const Flat& f : now) {
      if (size_t(f.level->depth) != d) continue;
      const auto& r = f.level->rows[f.index];
      if (!r) {
        blocked = true;  // its page is on its way
        continue;
      }
      if (expanded_.count(r->key)) {
        // Counted in `visible` once its count is known (expanded by hand before: maybe not yet).
        Level& cl = level(r->key, int(d) + 1);
        if (!cl.known) {
          if (set_.chain[d + 1] == "hand") {
            presize(cl, r->hands);
            visible += r->hands;
          } else {
            blocked = true;
          }
        }
        continue;
      }
      std::optional<uint64_t> n;
      Level* c = find_level(r->key);
      if (c && c->known) {
        n = count(*c);
      } else if (set_.chain[d + 1] == "hand") {
        n = r->hands;
      } else if (c) {
        ++probes;  // in flight
      } else if (probes < kProbes) {
        level(r->key, int(d) + 1);  // probed: its first page gives the count
        ++probes;
      }
      if (blocked || !n) {
        blocked = true;
        if (probes >= kProbes) break;
        continue;
      }
      if (visible + *n > uint64_t(kMaxVisible)) {
        status_ = "Expanded up to the 20,000-row limit; some groups stay collapsed";
        expand_all_ = false;
        return;
      }
      expanded_.insert(r->key);
      Level& cl = level(r->key, int(d) + 1);
      if (!cl.known) presize(cl, *n);
      visible += *n;
    }
    if (blocked) return;
  }
  expand_all_ = false;  // done
}

// A level whose row count is known before its first page (a `hand` level: its parent row's hands): its rows
// show as placeholders, and pages load as they come into view.
void HandTableModel::presize(Level& l, uint64_t n) {
  l.known = true;
  l.total = n;
  l.rows.assign(size_t(n), std::nullopt);
}

std::optional<HandTableRow> HandTableModel::totals() const {
  const auto it = levels_.find("");
  return it == levels_.end() ? std::nullopt : it->second.totals;
}

HandTableQuery HandTableModel::query_for(const std::string& within, int depth, uint32_t page) const {
  HandTableQuery q;
  q.path = ctx_.path;
  q.seat = ctx_.seat;
  q.group_by.assign(set_.chain.begin() + std::min<ptrdiff_t>(depth, ptrdiff_t(set_.chain.size())),
                    set_.chain.end());
  q.within = within.empty() ? set_.root_within : within;
  q.filter = set_.filter;
  if (set_.sort_key == "default") {
    // plo_ui.md §4.3: strongest-first sibling default for category/preflop group levels; leaves by reach.
    const std::string_view g0 = q.group_by.empty() ? std::string_view("hand") : std::string_view(q.group_by.front());
    if (g0 == "made" || g0 == "draw" || g0 == "pair" || g0 == "high" || g0 == "top2") {
      q.sort_key = "label";
      q.descending = true;
    } else if (g0 == "top2s") {
      q.sort_key = "label";
      q.descending = false;
    } else if (g0 == "suits") {
      q.sort_key = "label";
      q.descending = true;
    } else {
      q.sort_key = "reach";
      q.descending = true;
    }
  } else {
    q.sort_key = set_.sort_key;
    q.descending = set_.descending;
  }
  q.offset = page * kPageSize;
  q.limit = kPageSize;
  q.fields = set_.fields;
  q.custom_groups = set_.custom_groups;
  return q;
}

std::string HandTableModel::cache_key(const HandTableQuery& q) const {
  std::string k =
      ctx_.solution + '\x1f' + q.path + '\x1f' + std::to_string(q.seat) + '\x1f' + std::to_string(stamp_);
  for (const auto& g : q.group_by) k += '\x1f' + g;
  k += '\x1e' + q.within + '\x1f' + q.filter + '\x1f' + q.sort_key +
       (q.descending ? "\x1f"
                       "d"
                     : "\x1f"
                       "a") +
       '\x1f' + std::to_string(q.offset) + '\x1f' + std::to_string(q.limit) + '\x1f' +
       std::to_string(q.fields);
  if (!q.custom_groups.empty()) {
    k += '\x1d';
    for (const auto& cg : q.custom_groups) k += cg.name + '\x1f' + cg.expr + '\x1e';
  }
  return k;
}

const HandTablePage* HandTableModel::cache_get(const std::string& key) {
  const auto it = cache_map_.find(key);
  if (it == cache_map_.end()) return nullptr;
  cache_.splice(cache_.begin(), cache_, it->second);
  return &it->second->second;
}

void HandTableModel::cache_put(const std::string& key, const HandTablePage& p) {
  if (const auto it = cache_map_.find(key); it != cache_map_.end()) {
    it->second->second = p;
    cache_.splice(cache_.begin(), cache_, it->second);
    return;
  }
  cache_.emplace_front(key, p);
  cache_map_[key] = cache_.begin();
  while (cache_.size() > kCachePages) {
    cache_map_.erase(cache_.back().first);
    cache_.pop_back();
  }
}

std::vector<std::pair<std::string, uint32_t>> HandTableModel::wanted() const {
  std::vector<std::pair<std::string, uint32_t>> out;
  std::set<std::pair<std::string, uint32_t>> seen;
  auto want = [&](const Level& l, uint32_t page) {
    if (l.loaded.count(page) || l.pending.count(page) || l.failed.count(page)) return;
    if (seen.insert({l.within, page}).second) out.emplace_back(l.within, page);
  };
  // Levels without their first page: the top, expanded rows, expand-all probes.
  for (const auto& [w, l] : levels_)
    if (!l.known) want(l, 0);
  // Expand-all: every page above the last level (the rows it decides on).
  if (expand_all_)
    for (const Flat& f : flat_)
      if (size_t(f.level->depth) + 1 < set_.chain.size()) want(*f.level, f.index / kPageSize);
  // Pages of the viewport plus one page ahead.
  const size_t a = size_t(std::max(0, view_first_));
  const size_t b = std::min(flat_.size(), a + size_t(std::max(0, view_count_)) + kPageSize);
  for (size_t i = a; i < b; ++i) want(*flat_[i].level, flat_[i].index / kPageSize);
  return out;
}

void HandTableModel::set_viewport(int first, int count) {
  view_first_ = first;
  view_count_ = count;
}

std::vector<HandTableRequest> HandTableModel::requests() {
  std::vector<HandTableRequest> out;
  // Frozen-order refreshes: one query per level for its loaded rows.
  for (const auto& [w, frozen] : refresh_queue_) {
    Level* l = find_level(w);
    if (!l || !l->known || l->loaded.empty()) continue;
    HandTableQuery q = query_for(w, l->depth, 0);
    q.limit = uint32_t(std::min<uint64_t>(5000, uint64_t(*l->loaded.rbegin() + 1) * kPageSize));
    Pending p;
    p.within = w, p.generation = generation_, p.stamp = stamp_, p.refresh = true, p.cache_key = cache_key(q);
    const uint64_t id = next_id_++;
    inflight_[id] = p;
    out.push_back({id, std::move(q)});
  }
  refresh_queue_.clear();
  for (int round = 0; round < 64; ++round) {
    bool hit = false;
    std::set<std::pair<const Level*, uint32_t>> dirty;
    for (const auto& [w, page] : wanted()) {
      Level* l = find_level(w);
      if (!l) continue;
      HandTableQuery q = query_for(w, l->depth, page);
      const std::string key = cache_key(q);
      if (const HandTablePage* c = cache_get(key); c && c->status.ok()) {
        const HandTablePage copy = *c;
        apply_page(*l, page, copy, dirty);
        hit = true;
        continue;
      }
      Pending p;
      p.within = w, p.page = page, p.generation = generation_, p.stamp = stamp_, p.cache_key = key;
      l->pending.insert(page);
      const uint64_t id = next_id_++;
      inflight_[id] = p;
      out.push_back({id, std::move(q)});
    }
    if (!hit) break;
    if (expand_all_) expand_all_step();
    rebuild(std::move(dirty));
  }
  return out;
}

void HandTableModel::apply_page(Level& l, uint32_t page, const HandTablePage& p,
                                std::set<std::pair<const Level*, uint32_t>>& dirty) {
  if (!l.known || l.total != p.total_rows) {
    // First page, or a reload whose row count changed: the old rows go.
    l.known = true;
    l.total = p.total_rows;
    l.rows.assign(size_t(l.total), std::nullopt);
    l.loaded.clear();
    l.stale.clear();
  }
  if (l.depth == 0 || page == 0) l.totals = p.totals;
  // A key shows once per level: rows of other pages (another order: an older stamp, or a frozen order) with a
  // key of this page become placeholders, and their pages reload when in view.
  std::unordered_set<std::string> keys;
  for (const auto& r : p.rows) keys.insert(r.key);
  std::vector<uint32_t> hit;
  for (const std::set<uint32_t>* pages : {&l.loaded, &l.stale})
    for (const uint32_t q : *pages) {
      if (q == page) continue;
      bool any = false;
      for (size_t idx = size_t(q) * kPageSize; idx < std::min(l.rows.size(), size_t(q + 1) * kPageSize);
           ++idx)
        if (l.rows[idx] && keys.count(l.rows[idx]->key)) {
          l.rows[idx].reset();
          dirty.insert({&l, uint32_t(idx)});
          any = true;
        }
      if (any) hit.push_back(q);
    }
  for (const uint32_t q : hit) l.loaded.erase(q), l.stale.insert(q);
  for (size_t j = 0; j < p.rows.size(); ++j) {
    const size_t idx = size_t(page) * kPageSize + j;
    if (idx >= l.rows.size()) break;
    l.rows[idx] = p.rows[j];
    dirty.insert({&l, uint32_t(idx)});
  }
  l.loaded.insert(page);
  l.stale.erase(page);
}

void HandTableModel::apply_refresh(Level& l, const HandTablePage& p,
                                   std::set<std::pair<const Level*, uint32_t>>& dirty) {
  std::unordered_map<std::string, const HandTableRow*> by_key;
  for (const auto& r : p.rows) by_key[r.key] = &r;
  for (uint32_t i = 0; i < l.rows.size(); ++i) {
    if (!l.rows[i]) continue;
    const auto it = by_key.find(l.rows[i]->key);
    if (it == by_key.end()) continue;
    l.rows[i] = *it->second;
    dirty.insert({&l, i});
  }
  l.totals = p.totals;
}

void HandTableModel::drop_level(const std::string& within) {
  for (auto it = expanded_.begin(); it != expanded_.end();)
    it = (*it == within || under(*it, within)) ? expanded_.erase(it) : std::next(it);
  for (auto it = levels_.begin(); it != levels_.end();)
    it = (it->first == within || under(it->first, within)) ? levels_.erase(it) : std::next(it);
  for (auto& [id, p] : inflight_)
    if (p.within == within || under(p.within, within)) p.generation = 0;  // ignored on delivery
}

void HandTableModel::deliver(uint64_t id, const HandTablePage& page) {
  const auto it = inflight_.find(id);
  if (it == inflight_.end()) return;
  const Pending p = it->second;
  inflight_.erase(it);
  if (p.generation != generation_) return;
  Level* l = find_level(p.within);
  if (!l) return;
  if (!p.refresh) l->pending.erase(p.page);
  std::set<std::pair<const Level*, uint32_t>> dirty;
  if (page.status.code == Code::kNotFound && !p.within.empty()) {
    // The group is gone (another iteration or filter): collapse it into its parent.
    // The flat list may point into the levels about to go: rebuild without them first.
    expanded_.erase(p.within);
    rebuild();
    drop_level(p.within);
    status_ = "Group no longer present";
    expand_all_ = false;  // the rows it counted on changed
    return;
  }
  if (page.status.code == Code::kNotFound && p.within.empty() && !set_.root_within.empty()) {
    // Collapse stale root_within to its parent and reload instead of leaving page 0 failed/empty.
    const size_t slash = set_.root_within.rfind('/');
    set_.root_within = slash == std::string::npos ? "" : set_.root_within.substr(0, slash);
    reset();
    status_ = "Group no longer present";
    return;
  }
  if (!page.status.ok()) {
    status_ = page.status.message;
    if (!p.refresh) l->failed.insert(p.page);
    expand_all_ = false;  // it would wait for this page
    return;
  }
  if (p.refresh) {
    if (p.stamp != stamp_) return;  // a newer refresh or reload is on its way
    apply_refresh(*l, page, dirty);
  } else {
    cache_put(p.cache_key, page);  // under the stamp it was made for
    if (p.stamp == stamp_) {
      apply_page(*l, p.page, page, dirty);
    } else if (frozen_) {
      // Asked before the values changed while solving: its rows are in the frozen order; refresh them by key.
      apply_page(*l, p.page, page, dirty);
      queue_refresh(p.within);
    } else if (!l->known) {
      // The level's first page: show it and ask again.
      apply_page(*l, p.page, page, dirty);
      l->loaded.erase(p.page);
      l->stale.insert(p.page);
    } else {
      return;  // asked again under the new stamp when in view
    }
  }
  if (expand_all_) expand_all_step();
  rebuild(std::move(dirty));
}

std::vector<HandTableChange> HandTableModel::take_changes() {
  std::vector<HandTableChange> out;
  out.swap(changes_);
  return out;
}

}  // namespace gs::app
