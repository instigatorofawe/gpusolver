// Flush-dead merged index (PL1m, docs/design/pl1m.md §4): the merge as a pre-canonicalization step, then a
// Waugh-style ranking (configuration, per-suit colex subsets, multisets over interchangeable suits) of the live
// suits, then a capped rank multiset for the dead hole cards.
#include "gpusolver/merged_index.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "gpusolver/hand_indexer.hpp"

namespace gs {

namespace {

constexpr int kRanks = 13;
constexpr int kMaxSlots = 3;  // live suits: flop <= 3, turn <= 2, river <= 1

// C(n, k) for n <= 13, k <= 6 (subsets of the free ranks of a suit).
constexpr std::array<std::array<uint32_t, 7>, 14> make_binom13() {
  std::array<std::array<uint32_t, 7>, 14> t{};
  for (int n = 0; n <= 13; ++n) {
    t[size_t(n)][0] = 1;
    for (int k = 1; k <= 6; ++k)
      t[size_t(n)][size_t(k)] = n == 0 ? 0 : t[size_t(n - 1)][size_t(k - 1)] + t[size_t(n - 1)][size_t(k)];
  }
  return t;
}
inline constexpr auto kBinom13 = make_binom13();

// 13-bit mask of at most six ranks -> colex index among subsets of equal popcount: sum over set bits
// r_0 < r_1 < ... of C(r_j, j + 1). Masks of seven or more ranks do not occur (0).
constexpr std::array<uint16_t, 1u << kRanks> make_colex13() {
  std::array<uint16_t, 1u << kRanks> t{};
  for (uint32_t m = 0; m < (1u << kRanks); ++m) {
    uint32_t idx = 0;
    int j = 1;
    for (int r = 0; r < kRanks && j <= 6; ++r)
      if ((m >> r) & 1u) idx += kBinom13[size_t(r)][size_t(j++)];
    t[m] = uint16_t(idx);
  }
  return t;
}
inline constexpr auto kColex13 = make_colex13();

// C(w, i) for i in 1..3 (multisets of at most three subset indices; w < 1716 + 2).
constexpr uint64_t binom_upto3(uint64_t w, int i) {
  switch (i) {
    case 0: return 1;
    case 1: return w;
    case 2: return w < 2 ? 0 : w * (w - 1) / 2;
    default: return w < 3 ? 0 : w * (w - 1) * (w - 2) / 6;
  }
}

// The board's live suits as slots (pl1m.md §4).
struct Slots {
  int m = 0;
  std::array<uint16_t, 4> suit_mask{};    // board ranks per actual suit
  std::array<int8_t, 4> suit_slot{-1, -1, -1, -1};
  std::array<uint8_t, kMaxSlots> slot_suit{};
  std::array<uint8_t, kMaxSlots> f{};      // free ranks per slot
  std::array<uint8_t, kMaxSlots> block{};  // block id per slot (equal board masks)
  std::array<uint8_t, kRanks> cap{};       // dead capacity per rank
  CardMask mask = 0;

  uint64_t key() const {
    uint64_t k = uint64_t(m);
    for (int s = 0; s < kMaxSlots; ++s) k = (k << 4) | (s < m ? f[size_t(s)] : 0);
    for (int s = 1; s < kMaxSlots; ++s) k = (k << 1) | (s < m && block[size_t(s)] == block[size_t(s - 1)]);
    for (int r = 0; r < kRanks; ++r) k = (k << 3) | cap[size_t(r)];
    return k;
  }
};

Slots compute_slots(std::span<const Card> board) {
  Slots sl;
  const int n = int(board.size());
  std::array<int, 4> count{};
  for (Card c : board) {
    sl.suit_mask[size_t(suit_of(c))] |= uint16_t(1u << rank_of(c));
    ++count[size_t(suit_of(c))];
    sl.mask |= card_bit(c);
  }
  std::array<uint8_t, 4> live{};
  int m = 0;
  for (int s = 0; s < 4; ++s)
    if (count[size_t(s)] >= merged_live_min(n)) live[size_t(m++)] = uint8_t(s);
  // Slots by board mask descending; equal masks (a block) keep suit order, which does not matter.
  std::stable_sort(live.begin(), live.begin() + m,
                   [&](uint8_t a, uint8_t b) { return sl.suit_mask[a] > sl.suit_mask[b]; });
  if (m > kMaxSlots) throw std::logic_error("MergedIndexer: more than three live suits");
  sl.m = m;
  for (int i = 0; i < m; ++i) {
    const uint8_t s = live[size_t(i)];
    sl.slot_suit[size_t(i)] = s;
    sl.suit_slot[s] = int8_t(i);
    sl.f[size_t(i)] = uint8_t(kRanks - std::popcount(unsigned(sl.suit_mask[s])));
    sl.block[size_t(i)] =
        uint8_t(i == 0 ? 0
                       : sl.block[size_t(i - 1)] + (sl.suit_mask[s] != sl.suit_mask[live[size_t(i - 1)]]));
  }
  for (int r = 0; r < kRanks; ++r) {
    int c = 0;
    for (int s = 0; s < 4; ++s)
      if (sl.suit_slot[size_t(s)] < 0 && !((sl.suit_mask[size_t(s)] >> r) & 1u)) ++c;
    sl.cap[size_t(r)] = uint8_t(c);
  }
  return sl;
}

void check_cards(std::span<const Card> cards, size_t want, const char* what, CardMask* mask) {
  if (cards.size() != want)
    throw std::invalid_argument(std::string("MergedIndexer: ") + what + " needs " + std::to_string(want) +
                                " cards, got " + std::to_string(cards.size()));
  CardMask m = 0;
  for (Card c : cards) {
    if (c >= kNumCards) throw std::invalid_argument(std::string("MergedIndexer: bad card in ") + what);
    if (m & card_bit(c)) throw std::invalid_argument(std::string("MergedIndexer: duplicate card in ") + what);
    m |= card_bit(c);
  }
  *mask = m;
}

}  // namespace

namespace detail {

struct MergedSig {
  struct Group {
    uint8_t start = 0, len = 0;
    uint32_t domain = 0;  // C(f, k): subset indices of one slot
    uint32_t radix = 0;   // C(domain + len - 1, len): multisets of `len` of them
  };
  struct Cfg {
    uint32_t offset = 0, count = 0;
    std::array<uint8_t, kMaxSlots> k{};
    uint8_t d = 0;
    uint8_t ngroups = 0;
    std::array<Group, kMaxSlots> groups{};
    uint32_t dead_radix = 0;
  };

  int K = 0, m = 0;
  std::array<uint8_t, kMaxSlots> f{}, block{};
  std::array<uint8_t, kRanks> cap{};
  std::array<int, kMaxSlots> pow{};
  // N[r][j]: multisets of size j over ranks < r within the caps; P[r][j][x] = sum_{y < x} N[r][j - y].
  std::array<std::array<uint32_t, 7>, kRanks + 1> N{};
  std::array<std::array<std::array<uint32_t, 5>, 7>, kRanks> P{};
  std::vector<int16_t> cfg_of_key;
  std::vector<Cfg> cfgs;
  uint32_t total = 0;

  MergedSig(int hole_cards, const Slots& sl) : K(hole_cards), m(sl.m), f(sl.f), block(sl.block), cap(sl.cap) {
    N[0][0] = 1;
    for (int r = 0; r < kRanks; ++r)
      for (int j = 0; j <= K; ++j) {
        uint32_t sum = 0;
        for (int x = 0; x <= cap[size_t(r)] && x <= j; ++x) {
          if (x < 5) P[size_t(r)][size_t(j)][size_t(x)] = sum;
          sum += N[size_t(r)][size_t(j - x)];
        }
        for (int x = std::min<int>(cap[size_t(r)], j) + 1; x < 5; ++x) P[size_t(r)][size_t(j)][size_t(x)] = sum;
        N[size_t(r + 1)][size_t(j)] = sum;
      }
    int keys = 1;
    for (int s = 0; s < m; ++s) {
      pow[size_t(s)] = keys;
      keys *= K + 1;
    }
    cfg_of_key.assign(size_t(keys), int16_t(-1));
    std::array<uint8_t, kMaxSlots> k{};
    enumerate(0, 0, k);
  }

  // Configurations in lexicographic order of (k_0, ..., k_(m-1)), non-increasing inside a block.
  void enumerate(int s, int used, std::array<uint8_t, kMaxSlots>& k) {
    if (s == m) {
      const int d = K - used;
      if (N[kRanks][size_t(d)] == 0) return;
      Cfg c;
      c.k = k;
      c.d = uint8_t(d);
      c.dead_radix = N[kRanks][size_t(d)];
      uint64_t count = c.dead_radix;
      for (int i = 0; i < m;) {
        int j = i + 1;
        while (j < m && block[size_t(j)] == block[size_t(i)] && k[size_t(j)] == k[size_t(i)]) ++j;
        if (k[size_t(i)] > 0) {
          Group g;
          g.start = uint8_t(i);
          g.len = uint8_t(j - i);
          g.domain = kBinom13[f[size_t(i)]][k[size_t(i)]];
          const uint64_t radix = binom_upto3(uint64_t(g.domain) + g.len - 1, g.len);
          if (radix > 0xFFFFFFFFull) throw std::overflow_error("MergedIndexer: radix overflow");
          g.radix = uint32_t(radix);
          count *= radix;
          c.groups[c.ngroups++] = g;
        }
        i = j;
      }
      if (count > 0xFFFFFFFFull || uint64_t(total) + count > 0xFFFFFFFFull)
        throw std::overflow_error("MergedIndexer: classes on a board overflow u32");
      c.offset = total;
      c.count = uint32_t(count);
      total += c.count;
      int key = 0;
      for (int i = 0; i < m; ++i) key += k[size_t(i)] * pow[size_t(i)];
      cfg_of_key[size_t(key)] = int16_t(cfgs.size());
      cfgs.push_back(c);
      return;
    }
    int hi = std::min<int>(K - used, f[size_t(s)]);
    if (s > 0 && block[size_t(s)] == block[size_t(s - 1)]) hi = std::min<int>(hi, k[size_t(s - 1)]);
    for (int x = 0; x <= hi; ++x) {
      k[size_t(s)] = uint8_t(x);
      enumerate(s + 1, used + x, k);
    }
    k[size_t(s)] = 0;
  }
};

}  // namespace detail

namespace {
[[noreturn, gnu::noinline, gnu::cold]] void bad_hand(const char* what) {
  throw std::invalid_argument(std::string("MergedBoard: ") + what);
}
}  // namespace

uint32_t MergedBoard::local(const HoleCards& h) const {
  // Checked in every build (pl1m.md §8.7: a compare per card): a hand of the wrong variant or one that overlaps
  // the board would otherwise index past the configuration table or return another hand's id.
  if (sig_ == nullptr) [[unlikely]] bad_hand("not prepared (default-constructed)");
  if (h.k != k_) [[unlikely]] bad_hand("hand has the wrong number of hole cards for this indexer");
  const detail::MergedSig& sg = *sig_;
  std::array<uint32_t, kMaxSlots> hm{};
  std::array<uint8_t, kRanks> dc{};
  int d = 0;
  CardMask seen = 0;
  for (int i = 0; i < h.k; ++i) {
    const Card card = h.c[size_t(i)];
    if (card >= kNumCards) [[unlikely]] bad_hand("bad card in the hand");
    seen |= card_bit(card);
    const uint8_t code = code_[card];
    if (code & 0x80u) {
      ++dc[code & 15u];
      ++d;
    } else {
      hm[(code >> 4) & 3u] |= 1u << (code & 15u);
    }
  }
  if (std::popcount(seen) != h.k || (seen & board_mask_)) [[unlikely]]
    bad_hand("hand has duplicate cards or overlaps the board");
  const int m = sg.m;
  std::array<uint32_t, kMaxSlots> ks{}, idx{};
  for (int s = 0; s < m; ++s) {
    ks[size_t(s)] = uint32_t(std::popcount(hm[size_t(s)]));
    idx[size_t(s)] = kColex13[hm[size_t(s)]];
  }
  // Canonical order inside a block: (size, subset index) descending.
  auto order = [&](int a) {
    if (sg.block[size_t(a)] != sg.block[size_t(a + 1)]) return;
    const uint64_t x = (uint64_t(ks[size_t(a)]) << 32) | idx[size_t(a)];
    const uint64_t y = (uint64_t(ks[size_t(a + 1)]) << 32) | idx[size_t(a + 1)];
    if (x < y) {
      std::swap(ks[size_t(a)], ks[size_t(a + 1)]);
      std::swap(idx[size_t(a)], idx[size_t(a + 1)]);
    }
  };
  if (m >= 2) order(0);
  if (m == 3) {
    order(1);
    order(0);
  }
  int key = 0;
  for (int s = 0; s < m; ++s) key += int(ks[size_t(s)]) * sg.pow[size_t(s)];
  const detail::MergedSig::Cfg& c = sg.cfgs[size_t(sg.cfg_of_key[size_t(key)])];
  uint64_t v = 0;
  for (int g = 0; g < c.ngroups; ++g) {
    const auto& gr = c.groups[size_t(g)];
    // Slots hold the group's subset indices descending; ascending u_1 <= ... <= u_b, w_i = u_i + i - 1.
    uint64_t r = 0;
    for (int i = 1; i <= gr.len; ++i) r += binom_upto3(uint64_t(idx[size_t(gr.start + gr.len - i)]) + uint64_t(i - 1), i);
    v = v * gr.radix + r;
  }
  uint32_t rd = 0;
  int j = d;
  for (int r = kRanks - 1; r >= 0 && j > 0; --r) {
    const int x = dc[size_t(r)];
    if (x) {
      rd += sg.P[size_t(r)][size_t(j)][size_t(x)];
      j -= x;
    }
  }
  v = v * c.dead_radix + rd;
  return c.offset + uint32_t(v);
}

void MergedBoard::rank_live(std::span<uint32_t> out) const {
  if (sig_ == nullptr) bad_hand("not prepared (default-constructed)");
  const HandSpace hs(k_);
  if (out.size() != hs.live_count(board_mask_))
    throw std::invalid_argument("MergedBoard::rank_live: output size is not C(52 - n, K)");
  size_t i = 0;
  hs.for_each_live(board_mask_, [&](HandIndex, const HoleCards& h) { out[i++] = local(h); });
}

MergedIndexer::MergedIndexer(int hole_cards, int board_cards) : k_(hole_cards), n_(board_cards) {
  if (hole_cards < 4 || hole_cards > 6)
    throw std::invalid_argument("MergedIndexer: hole cards must be 4..6 (Omaha), got " + std::to_string(hole_cards));
  if (board_cards < 3 || board_cards > 5)
    throw std::invalid_argument("MergedIndexer: board cards must be 3..5, got " + std::to_string(board_cards));
  const RoundIndexer& bi = board_indexer(n_);
  const uint64_t nb = bi.total_classes();
  offsets_.assign(nb + 1, 0);
  sig_of_.assign(nb, 0);
  std::unordered_map<uint64_t, uint32_t> ids;
  for (uint64_t b = 0; b < nb; ++b) {
    const CanonicalResult cr = bi.unindex(b);
    const Slots sl = compute_slots(cr.canonical);
    const uint64_t key = sl.key();
    auto it = ids.find(key);
    if (it == ids.end()) {
      it = ids.emplace(key, uint32_t(sigs_.size())).first;
      sigs_.push_back(std::make_unique<detail::MergedSig>(k_, sl));
    }
    sig_of_[b] = it->second;
    offsets_[b + 1] = offsets_[b] + sigs_[it->second]->total;
  }
}

MergedIndexer::~MergedIndexer() = default;

void MergedIndexer::fill_board(std::span<const Card> board, uint64_t board_class, MergedBoard& out) const {
  const Slots sl = compute_slots(board);
  out.sig_ = sigs_[sig_of_[board_class]].get();
  assert(out.sig_->m == sl.m && out.sig_->f == sl.f && out.sig_->block == sl.block && out.sig_->cap == sl.cap);
  out.board_class_ = board_class;
  out.offset_ = offsets_[board_class];
  out.size_ = uint32_t(offsets_[board_class + 1] - offsets_[board_class]);
  out.board_mask_ = sl.mask;
  out.k_ = k_;
  for (int c = 0; c < kNumCards; ++c) {
    const int s = suit_of(Card(c)), r = rank_of(Card(c));
    const int slot = sl.suit_slot[size_t(s)];
    if (slot < 0) {
      out.code_[size_t(c)] = uint8_t(0x80u | unsigned(r));
    } else {
      const int comp = r - std::popcount(unsigned(sl.suit_mask[size_t(s)]) & ((1u << r) - 1u));
      out.code_[size_t(c)] = uint8_t((slot << 4) | comp);
    }
  }
}

MergedBoard MergedIndexer::prepare(std::span<const Card> board) const {
  CardMask bm = 0;
  check_cards(board, size_t(n_), "board", &bm);
  MergedBoard out;
  fill_board(board, board_indexer(n_).index(board), out);
  return out;
}

uint64_t MergedIndexer::index(std::span<const Card> hole, std::span<const Card> board) const {
  CardMask hmask = 0;
  check_cards(hole, size_t(k_), "hole cards", &hmask);
  const MergedBoard mb = prepare(board);
  if (hmask & mb.board_mask()) throw std::invalid_argument("MergedIndexer: hole cards overlap the board");
  return mb.index(*make_hole_cards(hole));
}

MergedClass MergedIndexer::unindex(uint64_t id) const {
  if (id >= total_classes()) throw std::out_of_range("MergedIndexer::unindex: id out of range");
  MergedClass out;
  out.board_class = uint64_t(std::upper_bound(offsets_.begin(), offsets_.end(), id) - offsets_.begin() - 1);
  out.local = uint32_t(id - offsets_[out.board_class]);
  out.board = board_indexer(n_).unindex(out.board_class).canonical;
  const Slots sl = compute_slots(out.board);
  const detail::MergedSig& sg = *sigs_[sig_of_[out.board_class]];
  const auto cit = std::upper_bound(sg.cfgs.begin(), sg.cfgs.end(), out.local,
                                    [](uint32_t x, const detail::MergedSig::Cfg& c) { return x < c.offset; }) - 1;
  const detail::MergedSig::Cfg& c = *cit;
  uint64_t v = out.local - c.offset;
  uint32_t rd = uint32_t(v % c.dead_radix);
  v /= c.dead_radix;
  std::array<uint32_t, kMaxSlots> idx{};
  for (int g = c.ngroups - 1; g >= 0; --g) {
    const auto& gr = c.groups[size_t(g)];
    uint64_t r = v % gr.radix;
    v /= gr.radix;
    // Colex unrank of w_1 < ... < w_b from [0, domain + b - 1); slot start + b - i gets u_i = w_i - (i - 1).
    for (int i = gr.len; i >= 1; --i) {
      uint64_t lo = uint64_t(i - 1), hi = uint64_t(gr.domain) + gr.len - 2;  // largest w with C(w, i) <= r
      while (lo < hi) {
        const uint64_t mid = (lo + hi + 1) / 2;
        if (binom_upto3(mid, i) <= r) lo = mid; else hi = mid - 1;
      }
      r -= binom_upto3(lo, i);
      idx[size_t(gr.start + gr.len - i)] = uint32_t(lo - uint64_t(i - 1));
    }
  }
  std::vector<Card> cards;
  for (int s = 0; s < sg.m; ++s) {
    const int k = c.k[size_t(s)];
    const int suit = sl.slot_suit[size_t(s)];
    std::array<int, kRanks> free{};
    int nf = 0;
    for (int r = 0; r < kRanks; ++r)
      if (!((sl.suit_mask[size_t(suit)] >> r) & 1u)) free[size_t(nf++)] = r;
    uint32_t r = idx[size_t(s)];
    for (int i = k; i >= 1; --i) {  // colex unrank of a k-subset of [0, f)
      int x = i - 1;
      while (x + 1 < nf && kBinom13[size_t(x + 1)][size_t(i)] <= r) ++x;
      r -= kBinom13[size_t(x)][size_t(i)];
      cards.push_back(make_card(free[size_t(x)], suit));
    }
  }
  int j = c.d;
  for (int r = kRanks - 1; r >= 0; --r) {
    int x = 0;
    while (x <= sg.cap[size_t(r)] && x <= j && rd >= sg.N[size_t(r)][size_t(j - x)]) {
      rd -= sg.N[size_t(r)][size_t(j - x)];
      ++x;
    }
    if (x > sg.cap[size_t(r)] || x > j) throw std::logic_error("MergedIndexer::unindex: dead multiset");
    j -= x;
    for (int s = 0; s < 4 && x > 0; ++s)
      if (sl.suit_slot[size_t(s)] < 0 && !((sl.suit_mask[size_t(s)] >> r) & 1u)) {
        cards.push_back(make_card(r, s));
        --x;
      }
  }
  out.hole = *make_hole_cards(cards);
  return out;
}

const MergedIndexer& merged_indexer(int hole_cards, int board_cards) {
  if (hole_cards < 4 || hole_cards > 6 || board_cards < 3 || board_cards > 5)
    throw std::invalid_argument("merged_indexer: hole cards 4..6 and board cards 3..5");
  static std::array<std::once_flag, 9> flags;
  static std::array<std::unique_ptr<MergedIndexer>, 9> inst;
  const size_t i = size_t((hole_cards - 4) * 3 + (board_cards - 3));
  std::call_once(flags[i], [&] { inst[i] = std::make_unique<MergedIndexer>(hole_cards, board_cards); });
  return *inst[i];
}

}  // namespace gs
