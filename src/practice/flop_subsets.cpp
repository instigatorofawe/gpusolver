// TR4 (docs/design/trainer.md §7.4, Decision 10; docs/design/tr4.md):
// Deterministic texture-stratified representative flop subsets (25, 49, 95, 184, and all 1,755
// Waugh-canonical flops) with calibrated weights summing to 1.0.
#include "practice/flop_subsets.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"

namespace gs::practice {

namespace {

inline constexpr int32_t kNumCanonicalFlops = 1755;
inline constexpr int32_t kNumRawFlops = 22100;

// The 10 five-card straight windows over ranks 0..12 (2..A): A2345, 23456, ..., TJQKA.
constexpr std::array<uint16_t, 10> kStraightWindows = {
    uint16_t((1u << 12) | 0x0Fu),  // A-2-3-4-5
    uint16_t(0x1Fu << 0),          // 2-3-4-5-6
    uint16_t(0x1Fu << 1),          // 3-4-5-6-7
    uint16_t(0x1Fu << 2),          // 4-5-6-7-8
    uint16_t(0x1Fu << 3),          // 5-6-7-8-9
    uint16_t(0x1Fu << 4),          // 6-7-8-9-T
    uint16_t(0x1Fu << 5),          // 7-8-9-T-J
    uint16_t(0x1Fu << 6),          // 8-9-T-J-Q
    uint16_t(0x1Fu << 7),          // 9-T-J-Q-K
    uint16_t(0x1Fu << 8),          // T-J-Q-K-A
};

struct CanonicalFlopInfo {
  int32_t flop_index = 0;  // [0, 1755)
  std::string board;       // 6-char canonical board string, e.g. "AsKd7c"
  int32_t multiplicity = 0;

  // Descending ranks [0..12] = [2..A]
  int8_t high_rank = 0;
  int8_t mid_rank = 0;
  int8_t low_rank = 0;

  // Texture strata:
  // pairedness: 0=unpaired, 1=paired, 2=trips
  // suitedness: 0=rainbow, 1=two-tone, 2=monotone
  // high_card:  0=A, 1=K, 2=Q, 3=J, 4=T, 5=Low (9-high and below)
  // connectedness: 0=disconnected, 1=semi-connected, 2=connected/wheel-connected
  int8_t pairedness = 0;
  int8_t suitedness = 0;
  int8_t high_card = 0;
  int8_t connectedness = 0;
};

// Enumerates all 1,755 Waugh-canonical 3-card flops in canonical index order [0, 1755).
std::vector<CanonicalFlopInfo> enumerate_canonical_flops() {
  const RoundIndexer& idx = flop_indexer();
  if (idx.total_classes() != uint64_t(kNumCanonicalFlops)) {
    throw std::logic_error("expected 1,755 canonical flops from flop_indexer()");
  }

  std::vector<CanonicalFlopInfo> out;
  out.reserve(kNumCanonicalFlops);

  int64_t total_mult = 0;
  for (int32_t i = 0; i < kNumCanonicalFlops; ++i) {
    const CanonicalResult r = idx.unindex(uint64_t(i));
    if (r.canonical.size() != 3) {
      throw std::logic_error("canonical flop does not have 3 cards");
    }

    CanonicalFlopInfo f;
    f.flop_index = i;
    f.multiplicity = int32_t(r.multiplicity);
    total_mult += f.multiplicity;

    f.board.reserve(6);
    std::array<int8_t, 3> ranks{};
    std::array<uint8_t, 4> suit_cnt{};
    std::array<uint8_t, 13> rank_cnt{};
    uint16_t rank_mask = 0;

    for (size_t k = 0; k < 3; ++k) {
      const Card c = r.canonical[k];
      f.board += card_string(c);
      const int rk = rank_of(c);
      const int su = suit_of(c);
      ranks[k] = int8_t(rk);
      ++suit_cnt[size_t(su)];
      ++rank_cnt[size_t(rk)];
      rank_mask |= uint16_t(1u << rk);
    }

    std::sort(ranks.begin(), ranks.end(), std::greater<int8_t>{});
    f.high_rank = ranks[0];
    f.mid_rank = ranks[1];
    f.low_rank = ranks[2];

    // Pairedness: 0=unpaired, 1=paired, 2=trips
    const uint8_t max_rc = *std::max_element(rank_cnt.begin(), rank_cnt.end());
    if (max_rc == 3) {
      f.pairedness = 2;
    } else if (max_rc == 2) {
      f.pairedness = 1;
    } else {
      f.pairedness = 0;
    }

    // Suitedness: 0=rainbow, 1=two-tone, 2=monotone
    const uint8_t max_sc = *std::max_element(suit_cnt.begin(), suit_cnt.end());
    if (max_sc == 3) {
      f.suitedness = 2;
    } else if (max_sc == 2) {
      f.suitedness = 1;
    } else {
      f.suitedness = 0;
    }

    // HighCardClass: 0=A, 1=K, 2=Q, 3=J, 4=T, 5=Low (9-high and below)
    if (f.high_rank >= 8) {
      f.high_card = int8_t(12 - f.high_rank);
    } else {
      f.high_card = 5;
    }

    // Connectedness: 0=disconnected, 1=semi-connected, 2=connected/wheel-connected
    int w3 = 0;
    int w2 = 0;
    for (uint16_t win : kStraightWindows) {
      const int hit = std::popcount(uint32_t(rank_mask & win));
      if (hit >= 3) ++w3;
      if (hit == 2) ++w2;
    }
    if (w3 >= 1) {
      f.connectedness = 2;
    } else if (w2 >= 2 || (f.high_rank - f.mid_rank <= 2) || (f.mid_rank - f.low_rank <= 2) ||
               (f.high_rank == 12 && f.low_rank <= 1)) {
      f.connectedness = 1;
    } else {
      f.connectedness = 0;
    }

    out.push_back(std::move(f));
  }

  if (total_mult != kNumRawFlops) {
    throw std::logic_error("canonical flop multiplicities do not sum to 22,100");
  }
  return out;
}

// Exact bounded integer water-filling + Hamilton (largest-remainder) apportionment of `total_slots`
// across cells with integer weights `weights`, upper bounds `caps`, and optional lower bound 1 for
// non-empty cells.
std::vector<int32_t> apportion_slots(const std::vector<int64_t>& weights, int32_t total_slots,
                                     const std::vector<int32_t>& caps, bool min_one) {
  const size_t k = weights.size();
  std::vector<int32_t> alloc(k, 0);
  if (total_slots <= 0) return alloc;

  std::vector<size_t> free_idx;
  free_idx.reserve(k);
  int64_t cap_sum = 0;
  for (size_t i = 0; i < k; ++i) {
    if (weights[i] > 0 && caps[i] > 0) {
      free_idx.push_back(i);
      cap_sum += caps[i];
    }
  }
  if (free_idx.empty()) return alloc;
  if (cap_sum <= int64_t(total_slots)) {
    for (size_t i : free_idx) alloc[i] = caps[i];
    return alloc;
  }

  std::vector<int32_t> lo(k, 0);
  int32_t lo_sum = 0;
  if (min_one) {
    for (size_t i : free_idx) {
      lo[i] = 1;
      ++lo_sum;
    }
    if (lo_sum > total_slots) {
      std::fill(lo.begin(), lo.end(), 0);
    }
  }

  int32_t rem = total_slots;
  while (!free_idx.empty()) {
    int64_t wsum = 0;
    for (size_t i : free_idx) wsum += weights[i];
    if (wsum <= 0) break;

    const int32_t pass_rem = rem;
    int64_t hi_excess = 0;
    int64_t lo_deficit = 0;
    for (size_t i : free_idx) {
      const int64_t num = int64_t(pass_rem) * weights[i];
      const int64_t hi_lim = int64_t(caps[i]) * wsum;
      const int64_t lo_lim = int64_t(lo[i]) * wsum;
      if (num > hi_lim) {
        hi_excess += num - hi_lim;
      } else if (num < lo_lim) {
        lo_deficit += lo_lim - num;
      }
    }

    if (hi_excess == 0 && lo_deficit == 0) break;

    // Clamp upper-violators and lower-violators in separate passes. When both exist simultaneously,
    // compare total excess vs deficit to clamp only the provably binding side so `rem` stays feasible.
    std::vector<size_t> next_free;
    next_free.reserve(free_idx.size());
    if (hi_excess > lo_deficit) {
      for (size_t i : free_idx) {
        if (int64_t(pass_rem) * weights[i] > int64_t(caps[i]) * wsum) {
          alloc[i] = caps[i];
          rem -= caps[i];
        } else {
          next_free.push_back(i);
        }
      }
    } else {
      for (size_t i : free_idx) {
        if (int64_t(pass_rem) * weights[i] < int64_t(lo[i]) * wsum) {
          alloc[i] = lo[i];
          rem -= lo[i];
        } else {
          next_free.push_back(i);
        }
      }
    }
    free_idx = std::move(next_free);
  }

  if (!free_idx.empty() && rem > 0) {
    int64_t wsum = 0;
    for (size_t i : free_idx) wsum += weights[i];
    std::vector<int64_t> rem_num(k, 0);
    int32_t used = 0;
    for (size_t i : free_idx) {
      const int64_t num = int64_t(rem) * weights[i];
      const int32_t fl = std::clamp(int32_t(num / wsum), lo[i], caps[i]);
      alloc[i] = fl;
      rem_num[i] = num - int64_t(alloc[i]) * wsum;
      used += fl;
    }
    int32_t left = rem - used;
    if (left > 0) {
      std::vector<size_t> cands;
      cands.reserve(free_idx.size());
      for (size_t i : free_idx) {
        if (alloc[i] < caps[i]) cands.push_back(i);
      }
      std::sort(cands.begin(), cands.end(), [&](size_t a, size_t b) {
        if (rem_num[a] != rem_num[b]) return rem_num[a] > rem_num[b];
        if (weights[a] != weights[b]) return weights[a] > weights[b];
        return a < b;
      });
      for (size_t idx = 0; idx < cands.size() && left > 0; ++idx) {
        ++alloc[cands[idx]];
        --left;
      }
    }
  }

  return alloc;
}

bool flop_medoid_less(const CanonicalFlopInfo* a, const CanonicalFlopInfo* b) {
  return std::tie(a->high_rank, a->mid_rank, a->low_rank, a->suitedness, a->flop_index) <
         std::tie(b->high_rank, b->mid_rank, b->low_rank, b->suitedness, b->flop_index);
}

// Sorts a stratum's flops by (high_rank, mid_rank, low_rank, suitedness, flop_index),
// partitions them into `m` contiguous clusters, picks the medoid of each cluster, and assigns
// each medoid the exact raw-flop weight of its cluster.
void pick_medoids(std::vector<const CanonicalFlopInfo*> group, int32_t m,
                  std::vector<std::pair<const CanonicalFlopInfo*, int64_t>>& out) {
  if (m <= 0 || group.empty()) return;
  std::sort(group.begin(), group.end(), flop_medoid_less);
  const size_t n = group.size();
  const size_t slots = std::min(size_t(m), n);
  for (size_t k = 0; k < slots; ++k) {
    const size_t start = (k * n) / slots;
    const size_t end = ((k + 1) * n) / slots;
    const size_t mid = start + (end - start) / 2;
    int64_t cluster_raw = 0;
    for (size_t j = start; j < end; ++j) {
      cluster_raw += group[j]->multiplicity;
    }
    out.emplace_back(group[mid], cluster_raw);
  }
}

api::FlopSubsetPreset build_stratified_subset(const std::vector<CanonicalFlopInfo>& all_flops, int32_t target_n,
                                              const std::string& id, const std::string& label) {
  // Level 1: group by (pairedness, suitedness) — 6 non-empty cells covering all 22,100 raw flops.
  std::map<std::pair<int8_t, int8_t>, std::vector<const CanonicalFlopInfo*>> ps_groups;
  for (const auto& f : all_flops) {
    ps_groups[{f.pairedness, f.suitedness}].push_back(&f);
  }

  std::vector<std::pair<int8_t, int8_t>> ps_keys;
  std::vector<int64_t> ps_weights;
  std::vector<int32_t> ps_caps;
  ps_keys.reserve(ps_groups.size());
  ps_weights.reserve(ps_groups.size());
  ps_caps.reserve(ps_groups.size());

  for (const auto& [key, vec] : ps_groups) {
    int64_t w = 0;
    for (const auto* f : vec) w += f->multiplicity;
    ps_keys.push_back(key);
    ps_weights.push_back(w);
    ps_caps.push_back(int32_t(vec.size()));
  }

  const bool ps_min_one = target_n >= int32_t(ps_keys.size());
  const std::vector<int32_t> ps_slots = apportion_slots(ps_weights, target_n, ps_caps, ps_min_one);

  std::vector<std::pair<const CanonicalFlopInfo*, int64_t>> picked;
  picked.reserve(size_t(target_n));

  for (size_t pi = 0; pi < ps_keys.size(); ++pi) {
    const int32_t m_ps = ps_slots[pi];
    if (m_ps <= 0) continue;
    const auto& g_ps = ps_groups[ps_keys[pi]];

    // Level 2: group by high_card within (pairedness, suitedness).
    std::map<int8_t, std::vector<const CanonicalFlopInfo*>> h_groups;
    for (const auto* f : g_ps) {
      h_groups[f->high_card].push_back(f);
    }

    if (m_ps < int32_t(h_groups.size())) {
      pick_medoids(g_ps, m_ps, picked);
      continue;
    }

    std::vector<int8_t> h_keys;
    std::vector<int64_t> h_weights;
    std::vector<int32_t> h_caps;
    h_keys.reserve(h_groups.size());
    h_weights.reserve(h_groups.size());
    h_caps.reserve(h_groups.size());
    for (const auto& [hk, vec] : h_groups) {
      int64_t w = 0;
      for (const auto* f : vec) w += f->multiplicity;
      h_keys.push_back(hk);
      h_weights.push_back(w);
      h_caps.push_back(int32_t(vec.size()));
    }

    const std::vector<int32_t> h_slots = apportion_slots(h_weights, m_ps, h_caps, true);
    for (size_t hi = 0; hi < h_keys.size(); ++hi) {
      const int32_t m_h = h_slots[hi];
      if (m_h <= 0) continue;
      const auto& g_h = h_groups[h_keys[hi]];

      // Level 3: group by connectedness within (pairedness, suitedness, high_card).
      std::map<int8_t, std::vector<const CanonicalFlopInfo*>> c_groups;
      for (const auto* f : g_h) {
        c_groups[f->connectedness].push_back(f);
      }

      if (m_h < int32_t(c_groups.size())) {
        pick_medoids(g_h, m_h, picked);
        continue;
      }

      std::vector<int8_t> c_keys;
      std::vector<int64_t> c_weights;
      std::vector<int32_t> c_caps;
      c_keys.reserve(c_groups.size());
      c_weights.reserve(c_groups.size());
      c_caps.reserve(c_groups.size());
      for (const auto& [ck, vec] : c_groups) {
        int64_t w = 0;
        for (const auto* f : vec) w += f->multiplicity;
        c_keys.push_back(ck);
        c_weights.push_back(w);
        c_caps.push_back(int32_t(vec.size()));
      }

      const std::vector<int32_t> c_slots = apportion_slots(c_weights, m_h, c_caps, true);
      for (size_t ci = 0; ci < c_keys.size(); ++ci) {
        const int32_t m_c = c_slots[ci];
        if (m_c <= 0) continue;
        pick_medoids(c_groups[c_keys[ci]], m_c, picked);
      }
    }
  }

  if (picked.size() != size_t(target_n)) {
    throw std::logic_error("stratified flop subset picked " + std::to_string(picked.size()) +
                           " flops, expected " + std::to_string(target_n));
  }
  int64_t total_raw_w = 0;
  for (const auto& [f, raw_w] : picked) {
    (void)f;
    total_raw_w += raw_w;
  }
  if (total_raw_w != int64_t(kNumRawFlops)) {
    throw std::logic_error("stratified flop subset raw weight sum " + std::to_string(total_raw_w) +
                           " != " + std::to_string(kNumRawFlops));
  }

  std::sort(picked.begin(), picked.end(),
            [](const auto& a, const auto& b) { return a.first->flop_index < b.first->flop_index; });

  api::FlopSubsetPreset preset;
  preset.id = id;
  preset.label = label;
  preset.count = int32_t(picked.size());
  preset.flops.reserve(picked.size());
  for (const auto& [f, raw_w] : picked) {
    api::FlopSubsetEntry e;
    e.board = f->board;
    e.flop_index = f->flop_index;
    e.weight = double(raw_w) / double(kNumRawFlops);
    preset.flops.push_back(std::move(e));
  }
  return preset;
}

api::FlopSubsetPreset build_all_subset(const std::vector<CanonicalFlopInfo>& all_flops) {
  api::FlopSubsetPreset preset;
  preset.id = "all";
  preset.label = "All 1,755 canonical flops";
  preset.count = int32_t(all_flops.size());
  preset.flops.reserve(all_flops.size());
  for (const auto& f : all_flops) {
    api::FlopSubsetEntry e;
    e.board = f.board;
    e.flop_index = f.flop_index;
    e.weight = double(f.multiplicity) / double(kNumRawFlops);
    preset.flops.push_back(std::move(e));
  }
  return preset;
}

const api::FlopSubsetPresetVec& cached_presets() {
  static const api::FlopSubsetPresetVec kPresets = [] {
    const std::vector<CanonicalFlopInfo> all_flops = enumerate_canonical_flops();
    api::FlopSubsetPresetVec vec;
    vec.reserve(5);
    vec.push_back(build_stratified_subset(all_flops, 25, "25", "25 flops (quick)"));
    vec.push_back(build_stratified_subset(all_flops, 49, "49", "49 flops (compact)"));
    vec.push_back(build_stratified_subset(all_flops, 95, "95", "95 flops (standard)"));
    vec.push_back(build_stratified_subset(all_flops, 184, "184", "184 flops (comprehensive)"));
    vec.push_back(build_all_subset(all_flops));
    return vec;
  }();
  return kPresets;
}

}  // namespace

api::FlopSubsetPresetVec build_flop_subset_presets() { return cached_presets(); }

api::FlopSubsetPreset get_flop_subset_preset(const std::string& id, api::Status& out) {
  out = {};
  for (const auto& p : cached_presets()) {
    if (p.id == id) return p;
  }
  out = {api::Code::kInvalidArgument,
         "unknown flop subset preset \"" + id + "\" (expected 25, 49, 95, 184, or all)", "subset_id"};
  api::FlopSubsetPreset err;
  err.status = out;
  return err;
}

}  // namespace gs::practice
