// Preflop classes and named top-% rankings (plo_ranking.hpp; docs/design/pl2.md §3).
#include "gpusolver/plo_ranking.hpp"

#include <array>
#include <memory>
#include <mutex>
#include <stdexcept>

#include "gpusolver/hand_indexer.hpp"

namespace gs {

namespace detail {
// Generated (src/core/plo_ranking_data.cpp, written by `plo_equity_bench --ranking`). plo4_eq_v1: the 16,432 PLO4
// preflop classes (RoundIndexer({4}) ids), best first; a count other than 16,432 (the placeholder before
// generation) means the build has no plo4_eq_v1.
extern const uint16_t kPlo4EqV1Order[];
extern const size_t kPlo4EqV1Count;
extern const uint64_t kPlo4EqV1Samples;
extern const uint64_t kPlo4EqV1Seed;
}  // namespace detail

namespace {

const RoundIndexer& indexer(int k) {
  // RoundIndexer({K}) per K, built on first use; a RoundIndexer is immutable afterwards.
  static std::array<std::unique_ptr<RoundIndexer>, kMaxHandCards + 1> idx;
  static std::array<std::once_flag, kMaxHandCards + 1> once;
  if (k < 2 || k > kMaxHandCards) throw std::invalid_argument("preflop classes: K must be 2 to 6");
  std::call_once(once[size_t(k)], [k] { idx[size_t(k)] = std::make_unique<RoundIndexer>(RoundSpec{uint8_t(k)}); });
  return *idx[size_t(k)];
}

const std::vector<PloRanking>& rankings() {
  static const std::vector<PloRanking> r = [] {
    std::vector<PloRanking> v;
    if (detail::kPlo4EqV1Count == 16432)
      v.push_back({"plo4_eq_v1", 4, "equity against one random hand, preflop to the river, Monte Carlo per class",
                   std::span<const uint16_t>(detail::kPlo4EqV1Order, detail::kPlo4EqV1Count),
                   detail::kPlo4EqV1Samples, detail::kPlo4EqV1Seed});
    return v;
  }();
  return r;
}

}  // namespace

std::span<const PloRanking> plo_rankings() { return rankings(); }

const PloRanking* find_plo_ranking(std::string_view name) {
  for (const PloRanking& r : rankings())
    if (r.name == name) return &r;
  return nullptr;
}

const PloRanking* default_plo_ranking(int cards) { return cards == 4 ? find_plo_ranking("plo4_eq_v1") : nullptr; }

uint32_t preflop_class(const HoleCards& h) { return uint32_t(indexer(h.k).index(h.cards())); }

uint32_t preflop_class_count(int cards) { return uint32_t(indexer(cards).total_classes()); }

std::span<const uint32_t> preflop_class_sizes(int cards) {
  if (cards < 2 || cards > 5) throw std::invalid_argument("preflop_class_sizes: K must be 2 to 5");
  static std::array<std::vector<uint32_t>, 6> sizes;
  static std::array<std::once_flag, 6> once;
  std::call_once(once[size_t(cards)], [cards] {
    const RoundIndexer& ix = indexer(cards);
    std::vector<uint32_t> s(size_t(ix.total_classes()), 0);
    HandSpace(cards).for_each_live(0, [&](HandIndex, const HoleCards& h) { ++s[size_t(ix.index(h.cards()))]; });
    sizes[size_t(cards)] = std::move(s);
  });
  return sizes[size_t(cards)];
}

std::vector<uint8_t> plo_ranking_band(const PloRanking& r, double lo_pct, double hi_pct) {
  const auto sizes = preflop_class_sizes(r.cards);
  std::vector<uint8_t> in(sizes.size(), 0);
  const double total = double(HandSpace(r.cards).size());
  // A small tolerance so a cut that lands exactly on a class boundary (100%, or a percentage computed from a
  // count) keeps that class despite rounding in p / 100 x total.
  const double lo = lo_pct / 100.0 * total + 1e-6, hi = hi_pct / 100.0 * total + 1e-6;
  double cum = 0;
  for (uint16_t c : r.order) {
    cum += double(sizes[c]);
    if (cum > hi) break;
    if (cum > lo) in[c] = 1;
  }
  return in;
}

}  // namespace gs
