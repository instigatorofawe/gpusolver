// C3' app core, PL6: the HandTableModel of the PLO hand views (docs/design/plo_ui.md §7.4; docs/design/pl6.md
// §3.6). Toolkit-free: PL7b binds it to a slint::Model; nothing here knows Slint.
//
// The rows are a tree of groups: level d lists the rows of `group_by = chain[d..]` within its parent row's
// key (gs::api::HandTableQuery, plo.md §6.3). The model keeps the flat list of visible rows (placeholders for
// rows not loaded yet), the expanded keys and, per level, the pages loaded. The host drives it:
//   1. set_viewport(first, count) after scrolling, expand / collapse on clicks;
//   2. requests() returns the queries to run (pages of 200, one page ahead of the viewport; never one that is
//   in
//      flight or in the 64-page cache), each with an id;
//   3. the host runs them off the UI thread (a QueryWorker; synchronously in tests) and calls deliver(id,
//   page);
//   4. take_changes() returns what the view must signal: reset / inserted / removed / changed ranges.
// Rules (plo_ui.md §7.4): expand-all stops at 20,000 visible rows and says so in status(); a `within` that no
// longer exists (kNotFound) collapses into its parent with "Group no longer present"; a values refresh
// re-requests the loaded rows and, while solving, keeps the order (rows updated in place by key: `changed`
// only). A change of context (solution, path, seat) or settings (chain, sort, filter, fields) resets the
// model.
//
// Thread safety: none; one owner thread (the UI thread). Pages are plain values, so delivering from the UI
// thread after a worker produced them is the intended use.
#pragma once

#include <cstdint>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "gpusolver/api/hand_query.hpp"

namespace gs::app {

struct HandTableContext {
  std::string solution;  // an id of the solution (file, job): part of the page cache key
  std::string path;
  int32_t seat = -1;
  bool operator==(const HandTableContext&) const = default;
};

struct HandTableSettings {
  std::vector<std::string> chain{"made", "draw", "iso"};  // group-by chain, outermost first
  std::string sort_key = "reach";
  bool descending = true;
  std::string filter;   // the query filter (plo_filter_text(...).text)
  uint32_t fields = 0;  // gs::api::HandTableField bits
  // PL7b: optional top-level drill-down scope (`within` for depth 0; "" = whole node) and custom groups.
  std::string root_within;
  gs::api::CustomHandGroupVec custom_groups;
  bool operator==(const HandTableSettings& o) const {
    if (chain != o.chain || sort_key != o.sort_key || descending != o.descending || filter != o.filter ||
        fields != o.fields || root_within != o.root_within || custom_groups.size() != o.custom_groups.size())
      return false;
    for (size_t i = 0; i < custom_groups.size(); ++i)
      if (custom_groups[i].name != o.custom_groups[i].name || custom_groups[i].expr != o.custom_groups[i].expr)
        return false;
    return true;
  }
};

struct HandTableChange {
  enum class Kind : uint8_t { kReset, kInserted, kRemoved, kChanged };
  Kind kind = Kind::kReset;
  int index = 0, count = 0;
  bool operator==(const HandTableChange&) const = default;
};

struct HandTableRequest {
  uint64_t id = 0;
  gs::api::HandTableQuery query;
};

// One visible row. `row` points into the model and stays valid until the next call that changes the model.
struct HandTableVisibleRow {
  int depth = 0;
  bool loaded = false;      // false: a placeholder (its page is not here yet)
  bool expandable = false;  // a loaded row above the chain's last level
  bool expanded = false;
  const gs::api::HandTableRow* row = nullptr;
};

class HandTableModel {
 public:
  static constexpr uint32_t kPageSize = 200;
  static constexpr int kMaxVisible = 20000;
  static constexpr size_t kCachePages = 64;
  static constexpr int kProbes = 32;  // expand-all: child-count probes in flight at most

  HandTableModel();

  // Any change resets the rows (pages stay in the cache).
  void set_context(const HandTableContext& c);
  void set_settings(const HandTableSettings& s);
  const HandTableContext& context() const { return ctx_; }
  const HandTableSettings& settings() const { return set_; }
  // The values' iteration (NodeView::values_iteration). A new stamp re-requests the loaded rows; with
  // `solving` the order is frozen (rows updated in place by key, pages in flight too: they are applied and
  // refreshed again). Without it pages reload as they come into view: rows of the old order show until then,
  // pages in flight from the old stamp are asked again, and a key shows at most once per level (a reloaded
  // page turns rows of other pages with its keys into placeholders).
  void set_values_stamp(uint64_t stamp, bool solving);
  // Explicitly unfreeze the sort order (e.g. when solving ends at the same iteration or on Refresh ⇧⌘R) and
  // mark loaded pages stale so rows re-sort on reload.
  void unfreeze();
  bool frozen() const { return frozen_; }
  uint64_t values_stamp() const { return stamp_; }

  int row_count() const { return int(flat_.size()); }
  HandTableVisibleRow row(int i) const;
  // The flat index of a loaded row by key, or -1.
  int find(const std::string& key) const;
  // The flat index of row `i`'s parent row (depth - 1), or -1 for top-level / invalid rows.
  int parent_row(int i) const;

  bool expand(int i);    // false when the row cannot expand (placeholder, last level, already expanded)
  bool collapse(int i);  // false when it is not expanded
  // Expands every row, level by level in row order, while the visible rows stay at most kMaxVisible: the
  // rows of each level are loaded first and every child count is known before its row expands (a `hand`
  // child level counts the row's hands and shows them as placeholders until their pages come into view;
  // other levels are probed by their first page, at most kProbes at a time), so the cap holds exactly. It
  // stops at the first row that does not fit and says so in status(). collapse_all undoes it.
  void expand_all();
  void collapse_all();

  void set_viewport(int first, int count);
  std::vector<HandTableRequest> requests();
  void deliver(uint64_t id, const gs::api::HandTablePage& page);
  std::vector<HandTableChange> take_changes();
  size_t in_flight() const { return inflight_.size(); }

  // The status line ("Group no longer present", the expand-all cap); "" when there is nothing to say.
  const std::string& status() const { return status_; }
  // The rows' total at the top level (selected hands), from the first page: the "N hands at this node" count.
  std::optional<gs::api::HandTableRow> totals() const;

  // The query of page `page` of the level within `within` (depth = its chain level).
  gs::api::HandTableQuery query_for(const std::string& within, int depth, uint32_t page) const;
  // The page cache's key of a query under this model's context and values stamp.
  std::string cache_key(const gs::api::HandTableQuery& q) const;

 private:
  struct Level {
    std::string within;
    int depth = 0;
    bool known = false;  // the first page arrived (total known)
    uint64_t total = 0;
    std::vector<std::optional<gs::api::HandTableRow>> rows;
    // Page numbers. loaded: rows of the current values stamp; stale: rows of an older stamp, shown until the
    // page reloads (asked for again when in view); failed: not asked again until a refresh.
    std::set<uint32_t> loaded, stale, pending, failed;
    std::optional<gs::api::HandTableRow> totals;
  };
  struct Flat {
    Level* level;
    uint32_t index;
  };
  struct Pending {
    std::string within;
    uint32_t page = 0;
    uint64_t generation = 0;
    uint64_t stamp = 0;    // the values stamp the query was made under
    bool refresh = false;  // a frozen-order refresh (offset 0, all loaded rows)
    std::string cache_key;
  };

  void reset();
  void rebuild(std::set<std::pair<const Level*, uint32_t>> dirty = {});
  void walk(Level& l, std::vector<Flat>& out);
  Level& level(const std::string& within, int depth);
  Level* find_level(const std::string& within);
  void apply_page(Level& l, uint32_t page, const gs::api::HandTablePage& p,
                  std::set<std::pair<const Level*, uint32_t>>& dirty);
  void apply_refresh(Level& l, const gs::api::HandTablePage& p,
                     std::set<std::pair<const Level*, uint32_t>>& dirty);
  void drop_level(const std::string& within);
  void expand_all_step();
  uint64_t count(const Level& l) const;  // visible rows of a level and its expanded descendants
  void queue_refresh(const std::string& within);
  void presize(Level& l, uint64_t n);
  bool can_expand(const Level& l, uint32_t i) const;
  const gs::api::HandTablePage* cache_get(const std::string& key);
  void cache_put(const std::string& key, const gs::api::HandTablePage& p);
  std::vector<std::pair<std::string, uint32_t>> wanted() const;  // (within, page) the viewport needs

  HandTableContext ctx_;
  HandTableSettings set_;
  uint64_t stamp_ = 0;
  bool frozen_ = false;
  uint64_t generation_ = 1, next_id_ = 1;
  std::map<std::string, Level> levels_;  // by `within` ("" = top)
  std::set<std::string> expanded_;
  std::vector<Flat> flat_;
  int view_first_ = 0, view_count_ = 50;
  bool expand_all_ = false;
  std::unordered_map<uint64_t, Pending> inflight_;
  std::vector<HandTableChange> changes_;
  std::string status_;
  // Page cache: LRU of kCachePages.
  std::list<std::pair<std::string, gs::api::HandTablePage>> cache_;
  std::unordered_map<std::string, std::list<std::pair<std::string, gs::api::HandTablePage>>::iterator>
      cache_map_;
  std::vector<std::pair<std::string, bool>> refresh_queue_;  // levels to refresh (within, frozen)
};

}  // namespace gs::app
