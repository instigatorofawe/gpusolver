// Waugh-style multi-round canonicalizer implementation (Kevin Waugh, 2013). gs_poker; moved from
// src/canon/canonicalizer.cpp by MC2 (docs/design/mc2.md §3), unchanged apart from the namespace.
#include "gpusolver/hand_indexer.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>

#include "gpusolver/combos.hpp"

namespace gs {

namespace {

uint64_t checked_mul_u64(uint64_t a, uint64_t b) {
  if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a) {
    throw std::overflow_error("RoundIndexer: class count overflows uint64_t");
  }
  return a * b;
}

uint64_t checked_add_u64(uint64_t a, uint64_t b) {
  if (b > std::numeric_limits<uint64_t>::max() - a) {
    throw std::overflow_error("RoundIndexer: class count overflows uint64_t");
  }
  return a + b;
}

// Exact C(n, k) in uint64_t, throwing std::overflow_error on overflow.
uint64_t binom_u64(uint64_t n, int k) {
  if (k < 0 || uint64_t(k) > n) return 0;
  if (k == 0 || uint64_t(k) == n) return 1;
  if (uint64_t(k) > n - uint64_t(k)) k = int(n - uint64_t(k));
  uint64_t res = 1;
  for (int i = 1; i <= k; ++i) {
    const uint64_t num = n - uint64_t(k - i);
    const uint64_t den = uint64_t(i);
    const uint64_t g = std::gcd(res, den);
    res = checked_mul_u64(res / g, num / (den / g));
  }
  return res;
}

// Small compile-time Pascal triangle for n <= 20, k <= 13.
constexpr std::array<std::array<uint32_t, 14>, 21> make_small_binom() {
  std::array<std::array<uint32_t, 14>, 21> t{};
  for (int n = 0; n <= 20; ++n) {
    t[size_t(n)][0] = 1;
    for (int k = 1; k <= 13 && k <= n; ++k) {
      t[size_t(n)][size_t(k)] = t[size_t(n - 1)][size_t(k - 1)] + t[size_t(n - 1)][size_t(k)];
    }
  }
  return t;
}

inline constexpr auto kSmallBinom = make_small_binom();

// 13-bit rank mask -> colexicographic subset index among subsets of equal popcount.
// For set bits r_0 < r_1 < ... < r_{k-1}, colex = sum_{j=0}^{k-1} C(r_j, j + 1).
constexpr std::array<uint16_t, 8192> make_mask_to_colex() {
  std::array<uint16_t, 8192> t{};
  for (uint32_t m = 0; m < 8192; ++m) {
    uint32_t idx = 0;
    int k = 1;
    for (int r = 0; r < 13; ++r) {
      if ((m >> r) & 1u) {
        idx += kSmallBinom[size_t(r)][size_t(k)];
        ++k;
      }
    }
    t[m] = uint16_t(idx);
  }
  return t;
}

inline constexpr auto kMaskToColex = make_mask_to_colex();

// Compresses `mask` by removing rank positions already set in `used` (which is disjoint from `mask`).
inline uint32_t compress_mask(uint32_t mask, uint32_t used) {
  if (used == 0 || mask == 0) return mask;
  // Fast path for single-card round (turn / river): 2 instructions.
  if ((mask & (mask - 1u)) == 0) {
    const int rk = std::countr_zero(mask);
    const int shift = std::popcount(used & ((1u << rk) - 1u));
    return 1u << (rk - shift);
  }
  uint32_t out = 0;
  uint32_t tmp = mask;
  while (tmp != 0) {
    const int rk = std::countr_zero(tmp);
    tmp &= tmp - 1u;
    const int shift = std::popcount(used & ((1u << rk) - 1u));
    out |= 1u << (rk - shift);
  }
  return out;
}

// Unranks colex index `idx` of a k-subset of {0, ..., n-1} into a bitmask over {0, ..., n-1}.
uint32_t colex_to_compressed_mask(uint32_t idx, int n, int k) {
  uint32_t out = 0;
  uint32_t rem = idx;
  int hi = n - 1;
  for (int j = k; j >= 1; --j) {
    // Find largest r in [j-1, hi] with C(r, j) <= rem.
    int r = hi;
    while (r >= j && kSmallBinom[size_t(r)][size_t(j)] > rem) --r;
    rem -= kSmallBinom[size_t(r)][size_t(j)];
    out |= 1u << r;
    hi = r - 1;
  }
  return out;
}

// Expands a compressed bitmask into actual 13-bit ranks using the set bits of `avail`.
uint32_t expand_mask(uint32_t compressed, uint32_t avail) {
  if (compressed == 0) return 0;
  uint32_t out = 0;
  int pos = 0;
  uint32_t a = avail;
  while (a != 0) {
    const int rk = std::countr_zero(a);
    a &= a - 1u;
    if ((compressed >> pos) & 1u) out |= 1u << rk;
    ++pos;
  }
  return out;
}

// Packs a suit's count vector (4 rounds, each 0..13 -> 4 bits) into 16 bits (round 0 most significant).
inline uint16_t pack_suit_counts(const std::array<uint8_t, kMaxRounds>& cnt, int num_rounds) {
  uint16_t k = 0;
  for (int r = 0; r < num_rounds; ++r) k = uint16_t((k << 4) | (cnt[size_t(r)] & 0xFu));
  return k;
}

// Packs all 4 sorted suit count vectors into a 64-bit key (suit 0 most significant).
inline uint64_t pack_config_key(const std::array<uint16_t, 4>& suit_keys) {
  return (uint64_t(suit_keys[0]) << 48) | (uint64_t(suit_keys[1]) << 32) |
         (uint64_t(suit_keys[2]) << 16) | uint64_t(suit_keys[3]);
}

// Weakly decreasing block (x_0 >= x_1 >= ... >= x_{len-1} >= 0) -> colex multiset index.
inline uint64_t encode_block(const uint64_t* x, int len) {
  if (len == 1) return x[0];
  if (len == 2) return x[1] + (x[0] * (x[0] + 1)) / 2;
  uint64_t idx = 0;
  for (int k = 0; k < len; ++k) {
    const uint64_t y = x[len - 1 - k] + uint64_t(k);
    idx += binom_u64(y, k + 1);
  }
  return idx;
}

// Inverse of encode_block: multiset index in [0, C(domain + len - 1, len)) -> weakly decreasing x[0..len-1].
void decode_block(uint64_t idx, uint64_t domain, int len, uint64_t* x) {
  if (len == 1) {
    x[0] = idx;
    return;
  }
  uint64_t rem = idx;
  uint64_t hi = domain + uint64_t(len) - 2;
  for (int k = len - 1; k >= 1; --k) {
    uint64_t lo = uint64_t(k);
    uint64_t r = hi;
    while (lo < r) {
      const uint64_t mid = lo + (r - lo + 1) / 2;
      if (binom_u64(mid, k + 1) <= rem) {
        lo = mid;
      } else {
        r = mid - 1;
      }
    }
    rem -= binom_u64(lo, k + 1);
    x[len - 1 - k] = lo - uint64_t(k);
    hi = lo - 1;
  }
  x[len - 1] = rem;
}

constexpr uint32_t kFact[5] = {1, 1, 2, 6, 24};

void validate_cards(std::span<const Card> cards, int expected) {
  if (int(cards.size()) != expected) {
    throw std::invalid_argument("expected " + std::to_string(expected) + " cards, got " +
                                std::to_string(cards.size()));
  }
  CardMask seen = 0;
  for (Card c : cards) {
    if (c >= kNumCards) throw std::invalid_argument("card index out of range (>= 52)");
    if (has_card(seen, c)) throw std::invalid_argument("duplicate card in hand/board");
    seen |= card_bit(c);
  }
}

}  // namespace

RoundIndexer::RoundIndexer(RoundSpec spec) : spec_(spec) {
  if (spec_.num_rounds == 0 || spec_.num_rounds > kMaxRounds) {
    throw std::invalid_argument("RoundSpec must have 1..4 rounds");
  }
  int sum = 0;
  for (int r = 0; r < spec_.num_rounds; ++r) {
    if (spec_.sizes[size_t(r)] == 0) {
      throw std::invalid_argument("RoundSpec round size must be >= 1");
    }
    sum += spec_.sizes[size_t(r)];
  }
  if (sum > kNumCards) {
    throw std::invalid_argument("RoundSpec total cards exceeds 52");
  }
  total_cards_ = sum;
  build_configs();
}

void RoundIndexer::build_configs() {
  const int R = spec_.num_rounds;
  // Generate all 4-tuples of suit count vectors N_0 >= N_1 >= N_2 >= N_3 (lexicographically)
  // such that sum_i N_i[r] == spec_.sizes[r] for every round r, and sum_r N_i[r] <= 13 for every i.
  // First enumerate all valid single-suit count vectors N with N[r] <= sizes[r] and sum(N) <= 13.
  std::vector<std::array<uint8_t, kMaxRounds>> suit_vecs;
  std::array<uint8_t, kMaxRounds> cur{};
  auto gen_suit = [&](auto&& self, int r, int used) -> void {
    if (r == R) {
      suit_vecs.push_back(cur);
      return;
    }
    const int max_take = std::min<int>(spec_.sizes[size_t(r)], 13 - used);
    for (int take = max_take; take >= 0; --take) {
      cur[size_t(r)] = uint8_t(take);
      self(self, r + 1, used + take);
    }
    cur[size_t(r)] = 0;
  };
  gen_suit(gen_suit, 0, 0);
  // suit_vecs is already in strict descending lexicographical order!

  std::array<uint8_t, kMaxRounds> rem{};
  for (int r = 0; r < R; ++r) rem[size_t(r)] = spec_.sizes[size_t(r)];
  std::array<std::array<uint8_t, kMaxRounds>, 4> chosen{};

  auto add_config = [&]() {
    Config cfg;
    cfg.counts = chosen;
    std::array<uint16_t, 4> sk{};
    for (int s = 0; s < 4; ++s) {
      sk[size_t(s)] = pack_suit_counts(chosen[size_t(s)], R);
      uint64_t dom = 1;
      int used = 0;
      std::array<uint64_t, kMaxRounds> round_cards{};
      for (int r = 0; r < R; ++r) {
        const int nr = chosen[size_t(s)][size_t(r)];
        round_cards[size_t(r)] = kSmallBinom[size_t(13 - used)][size_t(nr)];
        dom = checked_mul_u64(dom, round_cards[size_t(r)]);
        used += nr;
      }
      cfg.suit_domain[size_t(s)] = dom;
      uint64_t stride = 1;
      for (int r = R - 1; r >= 0; --r) {
        cfg.round_stride[size_t(s)][size_t(r)] = stride;
        stride = checked_mul_u64(stride, round_cards[size_t(r)]);
      }
    }
    cfg.key = pack_config_key(sk);

    // Partition 0..3 into blocks of equal suit keys.
    uint64_t cfg_size = 1;
    int s = 0;
    while (s < 4) {
      int e = s + 1;
      while (e < 4 && sk[size_t(e)] == sk[size_t(s)]) ++e;
      const int len = e - s;
      const uint64_t dom = cfg.suit_domain[size_t(s)];
      const uint64_t card = binom_u64(dom + uint64_t(len) - 1, len);
      const uint8_t b = cfg.num_blocks++;
      cfg.block_start[b] = uint8_t(s);
      cfg.block_len[b] = uint8_t(len);
      cfg.block_card[b] = card;
      cfg_size = checked_mul_u64(cfg_size, card);
      s = e;
    }
    cfg.offset = total_classes_;
    cfg.size = cfg_size;
    total_classes_ = checked_add_u64(total_classes_, cfg_size);
    configs_.push_back(cfg);
  };

  auto gen_cfg = [&](auto&& self, int suit, size_t start_idx) -> void {
    if (suit == 3) {
      // Last suit is forced to be `rem`.
      int sum = 0;
      for (int r = 0; r < R; ++r) sum += rem[size_t(r)];
      if (sum > 13) return;
      // Must satisfy chosen[2] >= rem (descending lexicographically).
      if (rem > chosen[2]) return;
      chosen[3] = rem;
      add_config();
      return;
    }
    for (size_t i = start_idx; i < suit_vecs.size(); ++i) {
      const auto& v = suit_vecs[i];
      bool fits = true;
      for (int r = 0; r < R; ++r) {
        if (v[size_t(r)] > rem[size_t(r)]) {
          fits = false;
          break;
        }
      }
      if (!fits) continue;
      for (int r = 0; r < R; ++r) rem[size_t(r)] -= v[size_t(r)];
      chosen[size_t(suit)] = v;
      self(self, suit + 1, i);
      for (int r = 0; r < R; ++r) rem[size_t(r)] += v[size_t(r)];
    }
  };
  gen_cfg(gen_cfg, 0, 0);

  key_to_config_.reserve(configs_.size());
  for (uint32_t i = 0; i < configs_.size(); ++i) {
    key_to_config_.emplace_back(configs_[i].key, i);
  }
  std::sort(key_to_config_.begin(), key_to_config_.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
}

const RoundIndexer::Config& RoundIndexer::find_config(uint64_t key) const {
  const auto it = std::lower_bound(key_to_config_.begin(), key_to_config_.end(), key,
                                   [](const auto& kv, uint64_t k) { return kv.first < k; });
  if (it == key_to_config_.end() || it->first != key) {
    throw std::logic_error("RoundIndexer: configuration key not found");
  }
  return configs_[it->second];
}

CanonicalResult RoundIndexer::canonicalize(std::span<const Card> cards) const {
  validate_cards(cards, total_cards_);
  const int R = spec_.num_rounds;

  // Step 1: Extract per-suit rank bitmasks per round.
  std::array<std::array<uint16_t, kMaxRounds>, 4> masks{};
  std::array<std::array<uint8_t, kMaxRounds>, 4> counts{};
  size_t pos = 0;
  for (int r = 0; r < R; ++r) {
    const int nr = spec_.sizes[size_t(r)];
    for (int i = 0; i < nr; ++i) {
      const Card c = cards[pos++];
      const int s = suit_of(c);
      const int rk = rank_of(c);
      masks[size_t(s)][size_t(r)] |= uint16_t(1u << rk);
      ++counts[size_t(s)][size_t(r)];
    }
  }

  // Step 2: Compute each suit's packed count key and within-suit dense index I(s).
  std::array<uint16_t, 4> suit_ckey{};
  std::array<uint64_t, 4> suit_idx{};
  for (int s = 0; s < 4; ++s) {
    suit_ckey[size_t(s)] = pack_suit_counts(counts[size_t(s)], R);
    uint64_t idx = 0;
    uint32_t used = 0;
    for (int r = 0; r < R; ++r) {
      const int nr = counts[size_t(s)][size_t(r)];
      const uint32_t card_space = kSmallBinom[size_t(13 - std::popcount(used))][size_t(nr)];
      uint32_t g = 0;
      if (nr > 0) {
        const uint32_t comp = compress_mask(masks[size_t(s)][size_t(r)], used);
        g = kMaskToColex[comp];
        used |= masks[size_t(s)][size_t(r)];
      }
      idx = idx * card_space + g;
    }
    suit_idx[size_t(s)] = idx;
  }

  // Step 3: Sort the 4 suits descending by (suit_ckey, suit_idx), ties broken by original suit ascending.
  std::array<uint8_t, 4> order{0, 1, 2, 3};
  auto greater_suit = [&](uint8_t a, uint8_t b) {
    if (suit_ckey[a] != suit_ckey[b]) return suit_ckey[a] > suit_ckey[b];
    if (suit_idx[a] != suit_idx[b]) return suit_idx[a] > suit_idx[b];
    return a < b;
  };
  // 4-element sorting network (5 comparisons).
  auto cmp_swap = [&](int i, int j) {
    if (greater_suit(order[size_t(j)], order[size_t(i)])) {
      std::swap(order[size_t(i)], order[size_t(j)]);
    }
  };
  cmp_swap(0, 2);
  cmp_swap(1, 3);
  cmp_swap(0, 1);
  cmp_swap(2, 3);
  cmp_swap(1, 2);

  // Step 4: Build suit permutation perm[orig_suit] = canon_suit, and compute dense index.
  CanonicalResult res;
  std::array<uint16_t, 4> sorted_ckey{};
  std::array<uint64_t, 4> sorted_idx{};
  for (int k = 0; k < 4; ++k) {
    res.suit_perm[order[size_t(k)]] = uint8_t(k);
    sorted_ckey[size_t(k)] = suit_ckey[order[size_t(k)]];
    sorted_idx[size_t(k)] = suit_idx[order[size_t(k)]];
  }

  const Config& cfg = find_config(pack_config_key(sorted_ckey));
  uint64_t within = 0;
  for (int b = 0; b < cfg.num_blocks; ++b) {
    const uint64_t bi = encode_block(&sorted_idx[cfg.block_start[size_t(b)]], cfg.block_len[size_t(b)]);
    within = within * cfg.block_card[size_t(b)] + bi;
  }
  res.index = cfg.offset + within;

  // Step 5: Compute orbit multiplicity (24 / |stabilizer|) and interchangeable-suit classes.
  uint32_t stab_size = 1;
  for (int k = 0; k < 4;) {
    int e = k + 1;
    while (e < 4 && sorted_ckey[size_t(e)] == sorted_ckey[size_t(k)] &&
           sorted_idx[size_t(e)] == sorted_idx[size_t(k)]) {
      ++e;
    }
    stab_size *= kFact[e - k];
    // order[k..e-1] are sorted ascending by original suit (tie-breaker above), so order[k] is the class minimum.
    const uint8_t rep = order[size_t(k)];
    for (int j = k; j < e; ++j) res.interchangeable[order[size_t(j)]] = rep;
    k = e;
  }
  res.multiplicity = 24u / stab_size;

  // Step 6: Build canonical cards, descending by Card index within each round.
  res.canonical.resize(size_t(total_cards_));
  size_t off = 0;
  for (int r = 0; r < R; ++r) {
    const int nr = spec_.sizes[size_t(r)];
    for (int i = 0; i < nr; ++i) {
      res.canonical[off + size_t(i)] = permute_suit(cards[off + size_t(i)], res.suit_perm);
    }
    std::sort(res.canonical.begin() + ptrdiff_t(off),
              res.canonical.begin() + ptrdiff_t(off + size_t(nr)),
              [](Card a, Card b) { return a > b; });
    off += size_t(nr);
  }
  return res;
}

uint64_t RoundIndexer::index(std::span<const Card> cards) const {
  validate_cards(cards, total_cards_);
  const int R = spec_.num_rounds;

  std::array<std::array<uint16_t, kMaxRounds>, 4> masks{};
  std::array<std::array<uint8_t, kMaxRounds>, 4> counts{};
  size_t pos = 0;
  for (int r = 0; r < R; ++r) {
    const int nr = spec_.sizes[size_t(r)];
    for (int i = 0; i < nr; ++i) {
      const Card c = cards[pos++];
      masks[size_t(suit_of(c))][size_t(r)] |= uint16_t(1u << rank_of(c));
      ++counts[size_t(suit_of(c))][size_t(r)];
    }
  }

  std::array<uint16_t, 4> suit_ckey{};
  std::array<uint64_t, 4> suit_idx{};
  for (int s = 0; s < 4; ++s) {
    suit_ckey[size_t(s)] = pack_suit_counts(counts[size_t(s)], R);
    uint64_t idx = 0;
    uint32_t used = 0;
    for (int r = 0; r < R; ++r) {
      const int nr = counts[size_t(s)][size_t(r)];
      const uint32_t card_space = kSmallBinom[size_t(13 - std::popcount(used))][size_t(nr)];
      uint32_t g = 0;
      if (nr > 0) {
        const uint32_t comp = compress_mask(masks[size_t(s)][size_t(r)], used);
        g = kMaskToColex[comp];
        used |= masks[size_t(s)][size_t(r)];
      }
      idx = idx * card_space + g;
    }
    suit_idx[size_t(s)] = idx;
  }

  auto cmp_swap = [&](int i, int j) {
    const bool swap = (suit_ckey[size_t(j)] > suit_ckey[size_t(i)]) ||
                      (suit_ckey[size_t(j)] == suit_ckey[size_t(i)] &&
                       suit_idx[size_t(j)] > suit_idx[size_t(i)]);
    if (swap) {
      std::swap(suit_ckey[size_t(i)], suit_ckey[size_t(j)]);
      std::swap(suit_idx[size_t(i)], suit_idx[size_t(j)]);
    }
  };
  cmp_swap(0, 2);
  cmp_swap(1, 3);
  cmp_swap(0, 1);
  cmp_swap(2, 3);
  cmp_swap(1, 2);

  const Config& cfg = find_config(pack_config_key(suit_ckey));
  uint64_t within = 0;
  for (int b = 0; b < cfg.num_blocks; ++b) {
    const uint64_t bi = encode_block(&suit_idx[cfg.block_start[size_t(b)]], cfg.block_len[size_t(b)]);
    within = within * cfg.block_card[size_t(b)] + bi;
  }
  return cfg.offset + within;
}

CanonicalResult RoundIndexer::unindex(uint64_t index) const {
  if (index >= total_classes_) {
    throw std::out_of_range("board/hand index " + std::to_string(index) + " out of range [0, " +
                            std::to_string(total_classes_) + ")");
  }
  const int R = spec_.num_rounds;

  // Binary search config containing `index`.
  auto it = std::upper_bound(configs_.begin(), configs_.end(), index,
                             [](uint64_t idx, const Config& c) { return idx < c.offset; });
  --it;
  const Config& cfg = *it;

  // Unpack block indices in reverse order (least significant block last).
  uint64_t rem = index - cfg.offset;
  std::array<uint64_t, 4> suit_idx{};
  for (int b = int(cfg.num_blocks) - 1; b >= 0; --b) {
    const uint64_t card = cfg.block_card[size_t(b)];
    const uint64_t bi = rem % card;
    rem /= card;
    const uint8_t start = cfg.block_start[size_t(b)];
    const uint8_t len = cfg.block_len[size_t(b)];
    decode_block(bi, cfg.suit_domain[start], len, &suit_idx[start]);
  }

  // Reconstruct rank masks per suit and round.
  std::array<std::array<uint16_t, kMaxRounds>, 4> masks{};
  for (int s = 0; s < 4; ++s) {
    uint64_t si = suit_idx[size_t(s)];
    std::array<uint32_t, kMaxRounds> g{};
    for (int r = 0; r < R; ++r) {
      const uint64_t stride = cfg.round_stride[size_t(s)][size_t(r)];
      g[size_t(r)] = uint32_t(si / stride);
      si %= stride;
    }
    uint32_t avail = 0x1FFFu;
    for (int r = 0; r < R; ++r) {
      const int nr = cfg.counts[size_t(s)][size_t(r)];
      if (nr == 0) continue;
      const int n_avail = std::popcount(avail);
      const uint32_t comp = colex_to_compressed_mask(g[size_t(r)], n_avail, nr);
      const uint32_t actual = expand_mask(comp, avail);
      masks[size_t(s)][size_t(r)] = uint16_t(actual);
      avail &= ~actual;
    }
  }

  CanonicalResult res;
  res.index = index;
  res.suit_perm = {0, 1, 2, 3};

  // Multiplicity & interchangeable suits on the canonical board.
  uint32_t stab_size = 1;
  for (int k = 0; k < 4;) {
    int e = k + 1;
    while (e < 4 && cfg.counts[size_t(e)] == cfg.counts[size_t(k)] &&
           suit_idx[size_t(e)] == suit_idx[size_t(k)]) {
      ++e;
    }
    stab_size *= kFact[e - k];
    for (int j = k; j < e; ++j) res.interchangeable[size_t(j)] = uint8_t(k);
    k = e;
  }
  res.multiplicity = 24u / stab_size;

  // Emit canonical cards descending by Card index within each round.
  res.canonical.reserve(size_t(total_cards_));
  for (int r = 0; r < R; ++r) {
    const size_t start = res.canonical.size();
    for (int s = 0; s < 4; ++s) {
      uint32_t m = masks[size_t(s)][size_t(r)];
      while (m != 0) {
        const int rk = std::countr_zero(m);
        m &= m - 1u;
        res.canonical.push_back(make_card(rk, s));
      }
    }
    std::sort(res.canonical.begin() + ptrdiff_t(start), res.canonical.end(),
              [](Card a, Card b) { return a > b; });
  }
  return res;
}

std::vector<std::array<uint8_t, 4>> RoundIndexer::stabilizer(std::span<const Card> cards) const {
  validate_cards(cards, total_cards_);
  const int R = spec_.num_rounds;
  // Two suits are in the same stabilizer orbit iff their per-round rank masks are identical.
  std::array<std::array<uint16_t, kMaxRounds>, 4> masks{};
  size_t pos = 0;
  for (int r = 0; r < R; ++r) {
    for (int i = 0; i < spec_.sizes[size_t(r)]; ++i) {
      const Card c = cards[pos++];
      masks[size_t(suit_of(c))][size_t(r)] |= uint16_t(1u << rank_of(c));
    }
  }
  std::vector<std::array<uint8_t, 4>> out;
  std::array<uint8_t, 4> p{0, 1, 2, 3};
  do {
    bool ok = true;
    for (int s = 0; s < 4; ++s) {
      if (masks[p[size_t(s)]] != masks[size_t(s)]) {
        ok = false;
        break;
      }
    }
    if (ok) out.push_back(p);
  } while (std::next_permutation(p.begin(), p.end()));
  return out;
}

const RoundIndexer& flop_indexer() {
  static const RoundIndexer kInst(RoundSpec{3});
  return kInst;
}

const RoundIndexer& turn_unordered_indexer() {
  static const RoundIndexer kInst(RoundSpec{4});
  return kInst;
}

const RoundIndexer& river_unordered_indexer() {
  static const RoundIndexer kInst(RoundSpec{5});
  return kInst;
}

const RoundIndexer& turn_ordered_indexer() {
  static const RoundIndexer kInst(RoundSpec{3, 1});
  return kInst;
}

const RoundIndexer& river_ordered_indexer() {
  static const RoundIndexer kInst(RoundSpec{3, 1, 1});
  return kInst;
}

const RoundIndexer& board_indexer(int num_cards, bool ordered_streets) {
  switch (num_cards) {
    case 3:
      return flop_indexer();
    case 4:
      return ordered_streets ? turn_ordered_indexer() : turn_unordered_indexer();
    case 5:
      return ordered_streets ? river_ordered_indexer() : river_unordered_indexer();
    default:
      throw std::invalid_argument("board must have 3, 4, or 5 cards (got " +
                                  std::to_string(num_cards) + ")");
  }
}

CanonicalResult canonicalize_board(std::span<const Card> board, bool ordered_streets) {
  return board_indexer(int(board.size()), ordered_streets).canonicalize(board);
}

CanonicalResult board_from_index(int num_cards, uint64_t index, bool ordered_streets) {
  return board_indexer(num_cards, ordered_streets).unindex(index);
}

std::vector<std::array<uint8_t, 4>> board_stabilizer(std::span<const Card> board,
                                                     bool ordered_streets) {
  return board_indexer(int(board.size()), ordered_streets).stabilizer(board);
}

std::array<uint8_t, 4> board_interchangeable_suits(std::span<const Card> board,
                                                   bool ordered_streets) {
  return canonicalize_board(board, ordered_streets).interchangeable;
}

const RoundIndexer& preflop_hand_indexer() {
  static const RoundIndexer kInst(RoundSpec{2});
  return kInst;
}

const RoundIndexer& flop_hand_indexer() {
  static const RoundIndexer kInst(RoundSpec{2, 3});
  return kInst;
}

const RoundIndexer& turn_hand_indexer() {
  static const RoundIndexer kInst(RoundSpec{2, 4});
  return kInst;
}

const RoundIndexer& river_hand_indexer() {
  static const RoundIndexer kInst(RoundSpec{2, 5});
  return kInst;
}

const RoundIndexer& hand_indexer(int board_cards) {
  switch (board_cards) {
    case 0:
      return preflop_hand_indexer();
    case 3:
      return flop_hand_indexer();
    case 4:
      return turn_hand_indexer();
    case 5:
      return river_hand_indexer();
    default:
      throw std::invalid_argument("hand_indexer: board must have 0, 3, 4, or 5 cards (got " +
                                  std::to_string(board_cards) + ")");
  }
}

}  // namespace gs
