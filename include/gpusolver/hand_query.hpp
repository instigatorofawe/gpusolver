// query_hands for K-card engines: the engine side of gs::api::HandTableQuery (PLO package PL6; contract
// docs/design/plo.md §6.3, design docs/design/pl6.md §2.2, §3).
//
// An engine serves a query by filling a HandQueryView for one seat at one node (spans over its own arrays, no
// copies) and calling query_hands with a HandQueryCache it keeps on its query worker. The cache holds the
// per-board facts (made categories, draw classes, suit-isomorphism ids) and compiled filter terms, bounded in
// bytes (LRU), so the first query on a board pays the classification (15-30 ms for a PLO4 flop, pl6.md §7)
// and later ones only aggregate. omaha_query_data adapts an OmahaSolver (pl4.md) to the view.
//
// Thread safety: query_hands is reentrant; a HandQueryCache may be shared between threads (a mutex guards the
// map; entries are immutable and shared, so eviction never frees data a query holds).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/variant.hpp"

namespace gs {

class OmahaSolver;

// One seat at one node. Every per-hand span indexes the positions of `hands` (solver order).
struct HandQueryView {
  Variant variant = Variant::kPlo4;
  std::span<const Card> board;     // the node's board: empty (preflop) or 3 to 5 cards (postflop)
  const HandSet* hands = nullptr;  // the seat's hands: ids ascending, cards, masks, initial weights
  uint64_t hands_key = 0;          // a stable id of the hand list for the caches (0: hashed from the ids)
  std::span<const float> reach;    // own reach along the path; hands touching the board must have 0
  std::span<const float>
      matchups;            // compatible opponent reach per hand (empty: values are weighted by reach)
  api::StringVec actions;  // the actor's actions; empty when this seat is not to act
  std::span<const float> strategy;   // actions x n, action-major (empty when not to act)
  std::span<const float> ev;         // per hand, chips (empty: not available)
  std::span<const float> equity;     // per hand, [0, 1] (empty: not available)
  std::span<const float> action_ev;  // actions x n (empty: not available)
  double pot = 0;                    // chips at the node (eqr, and `ev` comparisons in % of the pot)
  std::span<const int32_t> buckets;  // PL6x: per-hand card bucket (>= 0) on abstracted nodes; empty otherwise
  double opp_total_reach = 0;        // PL6x: total live opponent reach at the node (for kBlocks when matchups set)
  uint64_t values_key = 0;           // PL6x: stable node+iteration key for caching eqq:<n> bins (0 = hash reach+equity)
};

// Byte-bounded LRU of per-list, per-board and per-filter data (pl6.md §3.1). Default bound 128 MiB.
class HandQueryCache {
 public:
  explicit HandQueryCache(size_t max_bytes = size_t(128) << 20);
  ~HandQueryCache();
  HandQueryCache(const HandQueryCache&) = delete;
  HandQueryCache& operator=(const HandQueryCache&) = delete;

  size_t bytes() const;  // bytes of the entries kept
  size_t max_bytes() const { return max_bytes_; }
  size_t entries() const;
  uint64_t hits() const;
  uint64_t misses() const;
  void clear();

  // Internal (hand_query.cpp): get or build an entry of type T under `key`.
  struct Entry {
    virtual ~Entry() = default;
    virtual size_t bytes() const = 0;
  };
  std::shared_ptr<const Entry> find(const std::string& key);
  std::shared_ptr<const Entry> insert(const std::string& key, std::shared_ptr<const Entry> e);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  size_t max_bytes_;
};

// Serves one query. Never throws: errors are in the page's status (kInvalidArgument with a location for a bad
// query, kNotFound for a `within` with no hands left, kUnsupported for category keys on a hold'em view and
// for an `eq` / `ev` filter term on a view without equity / EV, at "filter").
// A query with a non-empty `within_at` is kUnsupported at "within_at" here (the engine resolves that node and
// calls the overload below).
api::HandTablePage query_hands(const HandQueryView& view, const api::HandTableQuery& q,
                               HandQueryCache& cache) noexcept;

// PL7e `within_at`: `within`, the filter and the custom groups select hands at `within_view` (the within_at
// node); the selected hands present at `view` are grouped and aggregated there. Both views must index the same
// hand list (kInvalidArgument at "within_at" otherwise). A `within` group with no hand at `within_view`, or
// none left at `view`: kNotFound at "within".
api::HandTablePage query_hands(const HandQueryView& view, const HandQueryView& within_view,
                               const api::HandTableQuery& q, HandQueryCache& cache) noexcept;

// The PLO filter of pl6.md §3.4 (api::check_hand_filter is this, for a variant name).
api::HandFilterCheck check_hand_filter(int cards, const std::string& text);

// ---- OmahaSolver adapter (pl6.md §3.3) ----

struct OmahaQueryOptions {
  bool equity = true;   // river nodes: per-hand equity against the opponent's reach at the node
  bool root_ev = true;  // the root: per-hand EV from root_values() (a best-response-free value pass)
};

// Both seats at one node of an OmahaSolver, owning its arrays; view(seat) points into them.
struct OmahaQueryData {
  Variant variant = Variant::kPlo4;
  std::vector<Card> board;
  const HandSet* hands[2] = {nullptr, nullptr};
  std::vector<float> reach[2], matchups[2], ev[2], equity[2];
  int actor = -1;  // -1 at a terminal
  api::StringVec actions;
  std::vector<float> strategy;  // actor: actions x n
  double pot = 0;
  HandQueryView view(int seat) const;
};

// `at` must be a decision or terminal node instance of the solver (not a chance node). Throws
// std::invalid_argument otherwise.
OmahaQueryData omaha_query_data(OmahaSolver& solver, NodeRef at, const OmahaQueryOptions& opts = {});

}  // namespace gs
