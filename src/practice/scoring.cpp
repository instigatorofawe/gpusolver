// TR3 (docs/design/trainer.md §6, §7.3; docs/design/tr1_tr3.md §3):
// All-in adjustment, unbiased AIVAT control variate, hero EV loss, and streaming session aggregation.
#include "practice/scoring.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/plo_equity.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/variant.hpp"

namespace gs::practice {

namespace {

constexpr std::array<uint8_t, 4> kIdentitySuits{0, 1, 2, 3};
constexpr uint32_t kFlopSampleStream = 241;
constexpr uint32_t kPreflopBoardStream = 242;
constexpr int kMaxRiverWalkDepth = 32;
constexpr int kMaxPassiveWalkSteps = 64;

// Lazily loads the verified preflop HU combo equity table if it is already present in the local cache
// (never generates or writes to disk on demand).
const gs::equity::HuComboTable* try_hu_combo_table() {
  static const std::optional<gs::equity::HuComboTable> kTable = []() -> std::optional<gs::equity::HuComboTable> {
    try {
      gs::equity::EnsureOptions opt;
      opt.generate = false;
      const auto path = gs::equity::ensure_table(gs::equity::TableKind::kHuCombo, opt);
      return gs::equity::read_hu_combo(path);
    } catch (...) {
      return std::nullopt;
    }
  }();
  return kTable ? &(*kTable) : nullptr;
}

uint64_t lcm_upto(int n) {
  uint64_t l = 1;
  for (int i = 2; i <= n; ++i) l = std::lcm(l, uint64_t(i));
  return l;
}

HoleCards combo_to_hole_cards(uint16_t combo) {
  const Hole h = combo_hole(int(combo));
  HoleCards hc;
  hc.k = 2;
  const Card lo = std::min(h.c1, h.c2);
  const Card hi = std::max(h.c1, h.c2);
  hc.c[0] = lo;
  hc.c[1] = hi;
  return hc;
}

Card map_card(Card c, const std::array<uint8_t, 4>& suit_map) {
  if (suit_map == kIdentitySuits) return c;
  return permute_suit(c, suit_map);
}

uint16_t map_combo(uint16_t combo, const std::array<uint8_t, 4>& suit_map) {
  if (suit_map == kIdentitySuits) return combo;
  return uint16_t(combo_index(permute_suit(combo_hole(int(combo)), suit_map)));
}

// Packing of live-seat relative rank order: 4 bits per seat = number of live seats ranked strictly above it.
// Two boards with the same key produce identical winners/ties for every main and side pot.
uint64_t ordering_key(const std::array<HandRank, kMaxSeats>& ranks, const std::array<int, kMaxSeats>& live_seats,
                      int nl) {
  uint64_t key = 0;
  for (int i = 0; i < nl; ++i) {
    const int s = live_seats[size_t(i)];
    const HandRank rs = ranks[size_t(s)];
    uint64_t above = 0;
    for (int j = 0; j < nl; ++j) {
      if (ranks[size_t(live_seats[size_t(j)])] > rs) ++above;
    }
    key |= (above << (4 * s));
  }
  return key;
}

std::array<HandRank, kMaxSeats> ranks_from_ordering_key(uint64_t key, const std::array<int, kMaxSeats>& live_seats,
                                                        int nl) {
  std::array<HandRank, kMaxSeats> ranks{};
  for (int i = 0; i < nl; ++i) {
    const int s = live_seats[size_t(i)];
    const uint64_t above = (key >> (4 * s)) & 0xFu;
    ranks[size_t(s)] = HandRank(kMaxSeats + 1 - int(above));
  }
  return ranks;
}

// Reusable set of ranked 5-card completions (either exact over C(rem, 5 - nb) or Monte Carlo sampled).
struct CompletionSet {
  int num_seats = 0;
  std::vector<std::array<HandRank, kMaxSeats>> ranks;

  void build_exact(int n_seats, const std::array<uint16_t, 10>& hole_combos, std::span<const Card> board,
                   uint32_t live_mask) {
    num_seats = n_seats;
    ranks.clear();
    if (n_seats <= 0 || board.size() > 5) return;

    std::array<Hole, kMaxSeats> holes{};
    CardMask used = 0;
    for (int s = 0; s < n_seats; ++s) {
      holes[size_t(s)] = combo_hole(int(hole_combos[size_t(s)]));
      used |= holes[size_t(s)].mask();
    }
    std::array<Card, 5> b{};
    for (size_t i = 0; i < board.size(); ++i) {
      b[i] = board[i];
      used |= card_bit(board[i]);
    }

    std::array<int, kMaxSeats> live_seats{};
    int nl = 0;
    for (int s = 0; s < n_seats; ++s) {
      if ((live_mask >> s) & 1u) live_seats[size_t(nl++)] = s;
    }
    if (nl <= 1) return;

    auto eval_board = [&](const std::array<Card, 5>& b5) {
      const BoardEval be(std::span<const Card>(b5.data(), 5));
      std::array<HandRank, kMaxSeats> rk{};
      for (int i = 0; i < nl; ++i) {
        const int s = live_seats[size_t(i)];
        rk[size_t(s)] = be.rank(holes[size_t(s)]);
      }
      ranks.push_back(rk);
    };

    const int nb = int(board.size());
    if (nb == 5) {
      ranks.reserve(1);
      eval_board(b);
      return;
    }

    std::array<Card, kNumCards> rem{};
    int nr = 0;
    for (int c = 0; c < kNumCards; ++c) {
      if (!has_card(used, Card(c))) rem[size_t(nr++)] = Card(c);
    }
    const int need = 5 - nb;
    if (nr < need) return;

    if (nb == 4) {
      ranks.reserve(size_t(nr));
      for (int x = 0; x < nr; ++x) {
        b[4] = rem[size_t(x)];
        eval_board(b);
      }
    } else if (nb == 3) {
      ranks.reserve(size_t(nr * (nr - 1) / 2));
      for (int x = 0; x < nr; ++x) {
        b[3] = rem[size_t(x)];
        for (int y = x + 1; y < nr; ++y) {
          b[4] = rem[size_t(y)];
          eval_board(b);
        }
      }
    } else {
      // Generic combination loop for nb in {0, 1, 2} (rarely used; all-in nb==0 uses O(1)-memory path).
      std::array<int, 5> pos{};
      for (int i = 0; i < need; ++i) pos[size_t(i)] = i;
      for (;;) {
        for (int i = 0; i < need; ++i) b[size_t(nb + i)] = rem[size_t(pos[size_t(i)])];
        eval_board(b);
        int i = need - 1;
        while (i >= 0 && pos[size_t(i)] == nr - need + i) --i;
        if (i < 0) break;
        ++pos[size_t(i)];
        for (int j = i + 1; j < need; ++j) pos[size_t(j)] = pos[size_t(j - 1)] + 1;
      }
    }
  }

  void build_sampled(int n_seats, const std::array<uint16_t, 10>& hole_combos, uint32_t live_mask, int num_samples,
                     uint64_t seed) {
    num_seats = n_seats;
    ranks.clear();
    if (n_seats <= 0 || num_samples <= 0) return;

    std::array<Hole, kMaxSeats> holes{};
    CardMask used = 0;
    for (int s = 0; s < n_seats; ++s) {
      holes[size_t(s)] = combo_hole(int(hole_combos[size_t(s)]));
      used |= holes[size_t(s)].mask();
    }

    std::array<int, kMaxSeats> live_seats{};
    int nl = 0;
    for (int s = 0; s < n_seats; ++s) {
      if ((live_mask >> s) & 1u) live_seats[size_t(nl++)] = s;
    }
    if (nl <= 1) return;

    std::array<Card, kNumCards> rem{};
    int nr = 0;
    for (int c = 0; c < kNumCards; ++c) {
      if (!has_card(used, Card(c))) rem[size_t(nr++)] = Card(c);
    }
    if (nr < 5) return;

    gs::mccfr::RngStream rng(seed, 0, kPreflopBoardStream, gs::mccfr::RngPurpose::kValuePass);
    ranks.reserve(size_t(num_samples));
    std::array<Card, 5> b{};
    for (int m = 0; m < num_samples; ++m) {
      for (int i = 0; i < 5; ++i) {
        const int j = i + int(rng.below(uint32_t(nr - i)));
        std::swap(rem[size_t(i)], rem[size_t(j)]);
        b[size_t(i)] = rem[size_t(i)];
      }
      const BoardEval be(std::span<const Card>(b.data(), 5));
      std::array<HandRank, kMaxSeats> rk{};
      for (int i = 0; i < nl; ++i) {
        const int s = live_seats[size_t(i)];
        rk[size_t(s)] = be.rank(holes[size_t(s)]);
      }
      ranks.push_back(rk);
    }
  }

  double expected_net(const PotInput& pi, const RakeRule& rake, int hero_seat) const {
    const uint32_t all = (uint32_t{1} << pi.num_seats) - 1u;
    const uint32_t live = all & ~pi.folded;
    const int nl = std::popcount(live);
    if (nl <= 1 || !((live >> hero_seat) & 1u)) {
      std::array<HandRank, kMaxSeats> dummy{};
      for (int s = 0; s < pi.num_seats; ++s) dummy[size_t(s)] = 1;
      return settle_pots(pi, dummy, rake).net[size_t(hero_seat)];
    }
    if (ranks.empty()) return 0.0;

    std::array<int, kMaxSeats> live_seats{};
    int idx = 0;
    for (int s = 0; s < pi.num_seats; ++s) {
      if ((live >> s) & 1u) live_seats[size_t(idx++)] = s;
    }

    if (nl == 2) {
      const int s0 = live_seats[0];
      const int s1 = live_seats[1];
      uint64_t w0 = 0, w1 = 0, tie = 0;
      for (const auto& rk : ranks) {
        if (rk[size_t(s0)] > rk[size_t(s1)]) {
          ++w0;
        } else if (rk[size_t(s1)] > rk[size_t(s0)]) {
          ++w1;
        } else {
          ++tie;
        }
      }
      double sum = 0.0;
      std::array<HandRank, kMaxSeats> syn{};
      if (w0 > 0) {
        syn[size_t(s0)] = 2;
        syn[size_t(s1)] = 1;
        sum += double(w0) * settle_pots(pi, syn, rake).net[size_t(hero_seat)];
      }
      if (w1 > 0) {
        syn[size_t(s0)] = 1;
        syn[size_t(s1)] = 2;
        sum += double(w1) * settle_pots(pi, syn, rake).net[size_t(hero_seat)];
      }
      if (tie > 0) {
        syn[size_t(s0)] = 1;
        syn[size_t(s1)] = 1;
        sum += double(tie) * settle_pots(pi, syn, rake).net[size_t(hero_seat)];
      }
      return sum / double(ranks.size());
    }

    // 3+ live seats: group identical relative orderings so settle_pots runs once per unique ordering.
    std::vector<uint64_t> keys;
    keys.reserve(ranks.size());
    for (const auto& rk : ranks) keys.push_back(ordering_key(rk, live_seats, nl));
    std::sort(keys.begin(), keys.end());

    double sum = 0.0;
    for (size_t i = 0; i < keys.size();) {
      size_t j = i + 1;
      while (j < keys.size() && keys[j] == keys[i]) ++j;
      const auto syn = ranks_from_ordering_key(keys[i], live_seats, nl);
      sum += double(j - i) * settle_pots(pi, syn, rake).net[size_t(hero_seat)];
      i = j;
    }
    return sum / double(ranks.size());
  }
};

// Seat/suit mapping context shared by ChanceEvent and BotDecisionEvent when evaluating a Source subtree.
struct SourceMapInfo {
  int num_seats = 0;
  int source_seats = 0;
  std::array<int, 10> source_to_table{};
  std::array<int64_t, 10> pre_root_committed{};
  std::array<int64_t, 10> root_committed{};
  std::array<int64_t, 10> dead{};
  bool is_projected_postflop = false;
  std::array<uint8_t, 4> suit_map{0, 1, 2, 3};
  uint32_t base_folded_mask = 0;
};

SourceMapInfo make_map_info(int table_num_seats, const Source* src, int source_seats_in,
                            const std::array<int, 10>& s2t_in, const std::array<int64_t, 10>& pre_root_committed,
                            const std::array<int64_t, 10>& dead, bool is_projected_postflop,
                            const std::array<uint8_t, 4>& suit_map, uint32_t base_folded_mask,
                            std::unordered_map<const Source*, std::array<int64_t, 10>>& root_commit_cache) {
  SourceMapInfo m;
  m.num_seats = table_num_seats;
  m.source_seats = source_seats_in > 0 ? source_seats_in : (src ? src->num_seats() : table_num_seats);
  m.source_seats = std::min(m.source_seats, kMaxSeats);
  const bool uninit_map = (m.source_seats > 1 && s2t_in[0] == 0 && s2t_in[1] == 0);
  for (int ss = 0; ss < m.source_seats; ++ss) {
    m.source_to_table[size_t(ss)] = (source_seats_in <= 0 || uninit_map) ? ss : s2t_in[size_t(ss)];
  }
  m.pre_root_committed = pre_root_committed;
  m.dead = dead;
  m.is_projected_postflop = is_projected_postflop;
  m.suit_map = suit_map;
  m.base_folded_mask = base_folded_mask;
  if (is_projected_postflop && src) {
    auto it = root_commit_cache.find(src);
    if (it == root_commit_cache.end()) {
      const SourceNode root = src->inspect("-");
      std::array<int64_t, 10> rc{};
      if (root.status.ok()) rc = root.committed;
      it = root_commit_cache.emplace(src, rc).first;
    }
    m.root_committed = it->second;
  }
  return m;
}

PotInput pot_input_at_node(const SourceNode& node, const SourceMapInfo& map, const HandScoringInput& in,
                           int board_cards) {
  PotInput pi;
  pi.num_seats = map.num_seats;
  pi.dead = map.dead;
  pi.folded = map.base_folded_mask;
  pi.odd_chip_unit = std::max<int64_t>(1, in.odd_chip_unit);
  if (map.is_projected_postflop) {
    pi.committed = map.pre_root_committed;
    for (int ss = 0; ss < map.source_seats; ++ss) {
      const int ts = map.source_to_table[size_t(ss)];
      if (ts < 0 || ts >= map.num_seats) continue;
      if ((node.folded_mask >> ss) & 1u) pi.folded |= (uint32_t{1} << ts);
      const int64_t delta = std::max<int64_t>(0, node.committed[size_t(ss)] - map.root_committed[size_t(ss)]);
      pi.committed[size_t(ts)] = map.pre_root_committed[size_t(ts)] + delta;
    }
  } else {
    for (int ss = 0; ss < map.source_seats; ++ss) {
      const int ts = map.source_to_table[size_t(ss)];
      if (ts < 0 || ts >= map.num_seats) continue;
      if ((node.folded_mask >> ss) & 1u) pi.folded |= (uint32_t{1} << ts);
      pi.committed[size_t(ts)] = std::max<int64_t>(0, node.committed[size_t(ss)]);
    }
  }

  const uint32_t all = (uint32_t{1} << pi.num_seats) - 1u;
  const uint32_t live = all & ~pi.folded;
  const int live_cnt = std::popcount(live);

  const bool preflop_fold_end =
      (node.kind == api::NodeKind::kTerminalFold && node.street == 0 && board_cards == 0);
  if (preflop_fold_end) {
    pi.saw_flop = false;
    pi.players_saw_flop = 0;
  } else if (board_cards >= 3 || node.street >= 1 || node.kind == api::NodeKind::kTerminalShowdown ||
             node.kind == api::NodeKind::kChance) {
    pi.saw_flop = true;
    // Only consult in.players_saw_flop once the flop has already been dealt (past-measurable).
    pi.players_saw_flop =
        (board_cards >= 3 && in.saw_flop && in.players_saw_flop >= live_cnt && in.players_saw_flop <= pi.num_seats)
            ? in.players_saw_flop
            : live_cnt;
  } else {
    pi.saw_flop = false;
    pi.players_saw_flop = 0;
  }
  return pi;
}

int pick_passive_action(const api::ActionVec& actions) {
  int check_idx = -1, call_idx = -1, nonfold_idx = -1;
  for (int i = 0; i < int(actions.size()); ++i) {
    switch (actions[size_t(i)].kind) {
      case api::ActionKind::kCheck:
        if (check_idx < 0) check_idx = i;
        break;
      case api::ActionKind::kCall:
        if (call_idx < 0) call_idx = i;
        break;
      case api::ActionKind::kFold:
        break;
      default:
        if (nonfold_idx < 0) nonfold_idx = i;
        break;
    }
  }
  if (check_idx >= 0) return check_idx;
  if (call_idx >= 0) return call_idx;
  if (nonfold_idx >= 0) return nonfold_idx;
  return 0;
}

// Walks the passive check-down line (check > call > non-fold) until fold, showdown, or chance node.
// Stopping at kChance is exact because checking down future streets adds 0 chips and 0 folds.
PotInput passive_terminal_pot(const Source* src, const std::string& start_path, const SourceMapInfo& map,
                              const HandScoringInput& in, int board_cards, const PotInput& fallback_pi,
                              bool& is_fold_terminal) {
  is_fold_terminal = false;
  if (!src || start_path.empty()) return fallback_pi;

  std::string cur = start_path;
  SourceNode last_ok;
  bool have_ok = false;

  for (int step = 0; step < kMaxPassiveWalkSteps; ++step) {
    const SourceNode node = src->inspect(cur);
    if (!node.status.ok()) break;
    last_ok = node;
    have_ok = true;

    if (node.kind == api::NodeKind::kTerminalFold) {
      is_fold_terminal = true;
      return pot_input_at_node(node, map, in, board_cards);
    }
    if (node.kind == api::NodeKind::kTerminalShowdown || node.kind == api::NodeKind::kChance) {
      return pot_input_at_node(node, map, in, board_cards);
    }
    if (node.child_paths.empty()) {
      return pot_input_at_node(node, map, in, board_cards);
    }

    // Short-circuit if hero has already folded: hero's payoff is fixed from here on.
    const PotInput pi_now = pot_input_at_node(node, map, in, board_cards);
    if ((pi_now.folded >> in.hero_seat) & 1u) {
      is_fold_terminal = true;
      return pi_now;
    }

    const int p_idx = pick_passive_action(node.actions);
    if (p_idx < 0 || p_idx >= int(node.child_paths.size())) return pi_now;
    cur = node.child_paths[size_t(p_idx)];
  }
  return have_ok ? pot_input_at_node(last_ok, map, in, board_cards) : fallback_pi;
}

// Exact known-hands recursive river subtree evaluation for 5-card boards.
double eval_river_subtree(const Source* src, const std::string& path, const SourceMapInfo& map,
                          const HandScoringInput& in, const std::array<HandRank, kMaxSeats>& ranks,
                          const PotInput& fallback_pi, int depth) {
  if (!src || path.empty()) return settle_pots(fallback_pi, ranks, in.rake).net[size_t(in.hero_seat)];
  const SourceNode node = src->inspect(path);
  if (!node.status.ok()) return settle_pots(fallback_pi, ranks, in.rake).net[size_t(in.hero_seat)];

  const PotInput pi = pot_input_at_node(node, map, in, 5);
  if (node.kind == api::NodeKind::kTerminalFold || node.kind == api::NodeKind::kTerminalShowdown ||
      node.kind == api::NodeKind::kChance || depth >= kMaxRiverWalkDepth || node.child_paths.empty()) {
    return settle_pots(pi, ranks, in.rake).net[size_t(in.hero_seat)];
  }

  // Hero folded -> net is fixed immediately.
  if ((pi.folded >> in.hero_seat) & 1u) {
    return -double(pi.committed[size_t(in.hero_seat)] + pi.dead[size_t(in.hero_seat)]);
  }

  const int k = int(node.child_paths.size());
  if (node.actor < 0 || node.actor >= map.source_seats) {
    return settle_pots(pi, ranks, in.rake).net[size_t(in.hero_seat)];
  }
  const int actor_ts = map.source_to_table[size_t(node.actor)];
  if (actor_ts < 0 || actor_ts >= in.num_seats) {
    return settle_pots(pi, ranks, in.rake).net[size_t(in.hero_seat)];
  }

  const uint16_t actor_combo = map_combo(in.hole_combos[size_t(actor_ts)], map.suit_map);
  const SourceRow row = src->query_row(path, actor_combo, false);

  double z = 0.0;
  const bool valid_row = row.status.ok() && int(row.probs.size()) == k;
  if (valid_row) {
    for (int a = 0; a < k; ++a) {
      if (row.probs[size_t(a)] > 0.0f) z += double(row.probs[size_t(a)]);
    }
  }

  double val = 0.0;
  for (int a = 0; a < k; ++a) {
    const double p = (valid_row && z > 0.0) ? (std::max(0.0, double(row.probs[size_t(a)])) / z) : (1.0 / double(k));
    if (!(p > 0.0)) continue;
    val += p * eval_river_subtree(src, node.child_paths[size_t(a)], map, in, ranks, pi, depth + 1);
  }
  return val;
}

// Evaluates a node at board.size() < 5 using a pre-built CompletionSet:
// passive check-down value, with optional 1-step solver lookahead on same-street decision nodes.
double eval_pre_river_node(const Source* src, const std::string& path, const SourceMapInfo& map,
                           const HandScoringInput& in, int board_cards, const CompletionSet& comp,
                           const PotInput& fallback_pi, bool allow_lookahead) {
  auto eval_passive = [&](const std::string& p) -> double {
    bool is_fold = false;
    const PotInput pi = passive_terminal_pot(src, p, map, in, board_cards, fallback_pi, is_fold);
    if (is_fold) {
      std::array<HandRank, kMaxSeats> dummy{};
      for (int s = 0; s < pi.num_seats; ++s) dummy[size_t(s)] = 1;
      return settle_pots(pi, dummy, in.rake).net[size_t(in.hero_seat)];
    }
    return comp.expected_net(pi, in.rake, in.hero_seat);
  };

  if (!allow_lookahead || !src || path.empty()) return eval_passive(path);

  const SourceNode node = src->inspect(path);
  if (!node.status.ok() || node.kind != api::NodeKind::kDecision || node.child_paths.empty()) {
    return eval_passive(path);
  }
  const PotInput pi = pot_input_at_node(node, map, in, board_cards);
  if ((pi.folded >> in.hero_seat) & 1u) {
    return -double(pi.committed[size_t(in.hero_seat)] + pi.dead[size_t(in.hero_seat)]);
  }
  if (node.actor < 0 || node.actor >= map.source_seats) return eval_passive(path);
  const int actor_ts = map.source_to_table[size_t(node.actor)];
  if (actor_ts < 0 || actor_ts >= in.num_seats) return eval_passive(path);

  const int k = int(node.child_paths.size());
  const uint16_t actor_combo = map_combo(in.hole_combos[size_t(actor_ts)], map.suit_map);
  const SourceRow row = src->query_row(path, actor_combo, false);
  double z = 0.0;
  const bool valid_row = row.status.ok() && int(row.probs.size()) == k;
  if (valid_row) {
    for (int a = 0; a < k; ++a) {
      if (row.probs[size_t(a)] > 0.0f) z += double(row.probs[size_t(a)]);
    }
  }
  if (!valid_row || !(z > 0.0)) return eval_passive(path);

  double val = 0.0;
  for (int a = 0; a < k; ++a) {
    const double p = std::max(0.0, double(row.probs[size_t(a)])) / z;
    if (!(p > 0.0)) continue;
    val += p * eval_passive(node.child_paths[size_t(a)]);
  }
  return val;
}

// Helper to pack up to 5 cards into a deterministic cache key for reusing CompletionSet within one hand.
uint64_t board_cache_key(std::span<const Card> board, uint32_t live_mask) {
  uint64_t k = uint64_t(board.size()) | (uint64_t(live_mask) << 4);
  for (size_t i = 0; i < board.size() && i < 5; ++i) {
    k |= (uint64_t(board[i]) << (16 + 8 * i));
  }
  return k;
}

std::string final_street_name(const api::PracticeHandRecord& rec) {
  int st = 0;
  if (rec.board.size() >= 5) {
    st = 3;
  } else if (rec.board.size() == 4) {
    st = 2;
  } else if (rec.board.size() == 3) {
    st = 1;
  }
  for (const auto& d : rec.decisions) {
    if (d.street > st) st = d.street;
  }
  switch (st) {
    case 0:
      return "preflop";
    case 1:
      return "flop";
    case 2:
      return "turn";
    default:
      return "river";
  }
}

std::string primary_source_key(const api::PracticeHandRecord& rec) {
  for (auto it = rec.decisions.rbegin(); it != rec.decisions.rend(); ++it) {
    if (it->is_hero && !it->source_label.empty()) return it->source_label;
  }
  for (auto it = rec.decisions.rbegin(); it != rec.decisions.rend(); ++it) {
    if (!it->source_label.empty()) return it->source_label;
  }
  if (!rec.settlement_kind.empty()) return rec.settlement_kind;
  return "unknown";
}

}  // namespace

std::array<double, 10> compute_exact_expected_net(int num_seats, const std::array<uint16_t, 10>& hole_combos,
                                                  std::span<const Card> board, const PotInput& pi,
                                                  const RakeRule& rake) {
  std::array<double, 10> out{};
  if (num_seats <= 0 || num_seats > kMaxSeats || board.size() > 5) return out;

  const int n = num_seats;
  const uint32_t all = (uint32_t{1} << n) - 1u;
  const uint32_t live = all & ~pi.folded;
  const int nl = std::popcount(live);
  if (nl == 0) return out;

  PotInput pi_eff = pi;
  pi_eff.num_seats = n;
  pi_eff.odd_chip_unit = std::max<int64_t>(1, pi_eff.odd_chip_unit);
  if (pi_eff.saw_flop) {
    if (pi_eff.players_saw_flop < nl) pi_eff.players_saw_flop = nl;
    if (pi_eff.players_saw_flop > n) pi_eff.players_saw_flop = n;
  }

  if (nl == 1) {
    std::array<HandRank, kMaxSeats> dummy{};
    for (int s = 0; s < n; ++s) dummy[size_t(s)] = 1;
    return settle_pots(pi_eff, std::span<const HandRank>(dummy.data(), size_t(n)), rake).net;
  }

  const Pots pots = build_pots(pi_eff);
  if (pots.count == 0) {
    std::array<HandRank, kMaxSeats> dummy{};
    for (int s = 0; s < n; ++s) dummy[size_t(s)] = 1;
    return settle_pots(pi_eff, std::span<const HandRank>(dummy.data(), size_t(n)), rake).net;
  }

  std::array<int, kMaxSeats> live_seats{};
  int idx = 0;
  for (int s = 0; s < n; ++s) {
    if ((live >> s) & 1u) live_seats[size_t(idx++)] = s;
  }

  // Block ALL `num_seats` dealt hole cards (including folded seats) plus `board` cards.
  std::array<Hole, kMaxSeats> holes{};
  CardMask used = 0;
  for (int s = 0; s < n; ++s) {
    holes[size_t(s)] = combo_hole(int(hole_combos[size_t(s)]));
    used |= holes[size_t(s)].mask();
  }
  std::array<Card, 5> b{};
  for (size_t i = 0; i < board.size(); ++i) {
    b[i] = board[i];
    used |= card_bit(board[i]);
  }

  const int nb = int(board.size());
  if (nb == 5) {
    const BoardEval be(std::span<const Card>(b.data(), 5));
    std::array<HandRank, kMaxSeats> ranks{};
    for (int i = 0; i < nl; ++i) {
      const int s = live_seats[size_t(i)];
      ranks[size_t(s)] = be.rank(holes[size_t(s)]);
    }
    return settle_pots(pi_eff, std::span<const HandRank>(ranks.data(), size_t(n)), rake).net;
  }

  // Preflop fast paths when no folded dead cards exist (nl == n).
  if (nb == 0 && nl == n) {
    // Fast path 1: 2-seat game, both live (at most 1 pot, no folded dead cards).
    if (n == 2) {
      const int s0 = live_seats[0];
      const int s1 = live_seats[1];
      std::array<HandRank, kMaxSeats> r0{}, r1{}, rt{};
      r0[size_t(s0)] = 2;
      r0[size_t(s1)] = 1;
      r1[size_t(s0)] = 1;
      r1[size_t(s1)] = 2;
      rt[size_t(s0)] = 1;
      rt[size_t(s1)] = 1;
      const Settlement st0 = settle_pots(pi_eff, std::span<const HandRank>(r0.data(), size_t(n)), rake);
      const Settlement st1 = settle_pots(pi_eff, std::span<const HandRank>(r1.data(), size_t(n)), rake);
      const Settlement stt = settle_pots(pi_eff, std::span<const HandRank>(rt.data(), size_t(n)), rake);

      if (std::abs(0.5 * (st0.net[size_t(s0)] + st1.net[size_t(s0)]) - stt.net[size_t(s0)]) < 1e-12 &&
          std::abs(0.5 * (st0.net[size_t(s1)] + st1.net[size_t(s1)]) - stt.net[size_t(s1)]) < 1e-12) {
        if (const auto* tbl = try_hu_combo_table()) {
          const double eq0 = tbl->equity(int(hole_combos[size_t(s0)]), int(hole_combos[size_t(s1)]));
          out[size_t(s0)] = eq0 * st0.net[size_t(s0)] + (1.0 - eq0) * st1.net[size_t(s0)];
          out[size_t(s1)] = eq0 * st0.net[size_t(s1)] + (1.0 - eq0) * st1.net[size_t(s1)];
          return out;
        }
      }

      std::array<HoleCards, 2> hands{combo_to_hole_cards(hole_combos[size_t(s0)]),
                                     combo_to_hole_cards(hole_combos[size_t(s1)])};
      const ExactEquity eq = exact_equity(Variant::kNlhe, std::span<const HoleCards>(hands), {}, 1);
      if (eq.boards > 0) {
        for (int s = 0; s < 2; ++s) {
          out[size_t(s)] = (double(eq.wins[0]) * st0.net[size_t(s)] + double(eq.wins[1]) * st1.net[size_t(s)] +
                            double(eq.ties[0]) * stt.net[size_t(s)]) /
                           double(eq.boards);
        }
      }
      return out;
    }

    // Fast path 2: all seats live, single pot eligible to all live seats, divisible by lcm(1..nl) * odd_chip_unit
    // (zero odd-chip asymmetry on any tie).
    if (pots.count == 1 && pots.pots[0].eligible == live) {
      const uint64_t lcm = lcm_upto(nl);
      if (uint64_t(pi_eff.odd_chip_unit) <= uint64_t(std::numeric_limits<Chips>::max()) / lcm) {
        const Chips unit = Chips(lcm) * pi_eff.odd_chip_unit;
        if (unit > 0 && (pots.pots[0].amount % unit) == 0) {
          std::vector<HoleCards> hands;
          hands.reserve(size_t(nl));
          for (int i = 0; i < nl; ++i) {
            hands.push_back(combo_to_hole_cards(hole_combos[size_t(live_seats[size_t(i)])]));
          }
          const ExactEquity eq = exact_equity(Variant::kNlhe, std::span<const HoleCards>(hands), {}, 1);
          double r = 0.0;
          if (rake.raked() && (pi_eff.saw_flop || !rake.no_flop_no_drop) && pots.total > 0) {
            r = std::min(rake.rate * double(pots.total),
                         rake.cap_for(n, pi_eff.saw_flop ? pi_eff.players_saw_flop : 0));
          }
          for (int i = 0; i < nl; ++i) {
            const int s = live_seats[size_t(i)];
            out[size_t(s)] =
                double(pots.returned[size_t(s)] - pi_eff.committed[size_t(s)] - pi_eff.dead[size_t(s)]) +
                eq.equity(size_t(i)) * (double(pots.pots[0].amount) - r);
          }
          return out;
        }
      }
    }
  }

  // General exact enumeration over all C(52 - used, 5 - nb) runouts with exact side pots, odd chips, and rake.
  std::array<Card, kNumCards> rem{};
  int nr = 0;
  for (int c = 0; c < kNumCards; ++c) {
    if (!has_card(used, Card(c))) rem[size_t(nr++)] = Card(c);
  }
  const int need = 5 - nb;
  if (nr < need) return out;

  auto for_each_completion = [&](auto&& visit) {
    if (nb == 4) {
      for (int i0 = 0; i0 < nr; ++i0) {
        b[4] = rem[size_t(i0)];
        visit(b);
      }
    } else if (nb == 3) {
      for (int i0 = 0; i0 < nr - 1; ++i0) {
        b[3] = rem[size_t(i0)];
        for (int i1 = i0 + 1; i1 < nr; ++i1) {
          b[4] = rem[size_t(i1)];
          visit(b);
        }
      }
    } else if (nb == 0) {
      for (int i0 = 0; i0 < nr - 4; ++i0) {
        b[0] = rem[size_t(i0)];
        for (int i1 = i0 + 1; i1 < nr - 3; ++i1) {
          b[1] = rem[size_t(i1)];
          for (int i2 = i1 + 1; i2 < nr - 2; ++i2) {
            b[2] = rem[size_t(i2)];
            for (int i3 = i2 + 1; i3 < nr - 1; ++i3) {
              b[3] = rem[size_t(i3)];
              for (int i4 = i3 + 1; i4 < nr; ++i4) {
                b[4] = rem[size_t(i4)];
                visit(b);
              }
            }
          }
        }
      }
    } else {
      std::array<int, 5> pos{};
      for (int i = 0; i < need; ++i) pos[size_t(i)] = i;
      for (;;) {
        for (int i = 0; i < need; ++i) b[size_t(nb + i)] = rem[size_t(pos[size_t(i)])];
        visit(b);
        int i = need - 1;
        while (i >= 0 && pos[size_t(i)] == nr - need + i) --i;
        if (i < 0) break;
        ++pos[size_t(i)];
        for (int j = i + 1; j < need; ++j) pos[size_t(j)] = pos[size_t(j - 1)] + 1;
      }
    }
  };

  if (nl == 2) {
    const int s0 = live_seats[0];
    const int s1 = live_seats[1];
    const Hole h0 = holes[size_t(s0)];
    const Hole h1 = holes[size_t(s1)];
    uint64_t w0 = 0, w1 = 0, tie = 0;
    for_each_completion([&](const std::array<Card, 5>& b5) {
      const BoardEval be(std::span<const Card>(b5.data(), 5));
      const HandRank r0 = be.rank(h0);
      const HandRank r1 = be.rank(h1);
      if (r0 > r1) {
        ++w0;
      } else if (r1 > r0) {
        ++w1;
      } else {
        ++tie;
      }
    });
    const uint64_t total = w0 + w1 + tie;
    if (total == 0) return out;
    std::array<double, 10> sum{};
    std::array<HandRank, kMaxSeats> syn{};
    auto accum = [&](uint64_t cnt, HandRank rk0, HandRank rk1) {
      if (cnt == 0) return;
      syn[size_t(s0)] = rk0;
      syn[size_t(s1)] = rk1;
      const Settlement st = settle_pots(pi_eff, std::span<const HandRank>(syn.data(), size_t(n)), rake);
      for (int s = 0; s < n; ++s) sum[size_t(s)] += double(cnt) * st.net[size_t(s)];
    };
    accum(w0, 2, 1);
    accum(w1, 1, 2);
    accum(tie, 1, 1);
    for (int s = 0; s < n; ++s) out[size_t(s)] = sum[size_t(s)] / double(total);
    return out;
  }

  if (nl == 3) {
    const int s0 = live_seats[0];
    const int s1 = live_seats[1];
    const int s2 = live_seats[2];
    const Hole h0 = holes[size_t(s0)];
    const Hole h1 = holes[size_t(s1)];
    const Hole h2 = holes[size_t(s2)];
    std::array<uint64_t, 27> counts3{};
    uint64_t total = 0;
    for_each_completion([&](const std::array<Card, 5>& b5) {
      const BoardEval be(std::span<const Card>(b5.data(), 5));
      const HandRank r0 = be.rank(h0);
      const HandRank r1 = be.rank(h1);
      const HandRank r2 = be.rank(h2);
      const int c01 = (r0 > r1) ? 2 : (r0 < r1 ? 0 : 1);
      const int c02 = (r0 > r2) ? 2 : (r0 < r2 ? 0 : 1);
      const int c12 = (r1 > r2) ? 2 : (r1 < r2 ? 0 : 1);
      ++counts3[size_t(c01 * 9 + c02 * 3 + c12)];
      ++total;
    });
    if (total == 0) return out;
    std::array<double, 10> sum{};
    std::array<HandRank, kMaxSeats> syn{};
    for (int code = 0; code < 27; ++code) {
      const uint64_t cnt = counts3[size_t(code)];
      if (cnt == 0) continue;
      const int c01 = code / 9;
      const int c02 = (code / 3) % 3;
      const int c12 = code % 3;
      const int above0 = (c01 == 0 ? 1 : 0) + (c02 == 0 ? 1 : 0);
      const int above1 = (c01 == 2 ? 1 : 0) + (c12 == 0 ? 1 : 0);
      const int above2 = (c02 == 2 ? 1 : 0) + (c12 == 2 ? 1 : 0);
      syn[size_t(s0)] = HandRank(4 - above0);
      syn[size_t(s1)] = HandRank(4 - above1);
      syn[size_t(s2)] = HandRank(4 - above2);
      const Settlement st = settle_pots(pi_eff, std::span<const HandRank>(syn.data(), size_t(n)), rake);
      for (int s = 0; s < n; ++s) sum[size_t(s)] += double(cnt) * st.net[size_t(s)];
    }
    for (int s = 0; s < n; ++s) out[size_t(s)] = sum[size_t(s)] / double(total);
    return out;
  }

  std::unordered_map<uint64_t, uint64_t> counts;
  counts.reserve(64);
  uint64_t total = 0;
  std::array<HandRank, kMaxSeats> rk{};
  for_each_completion([&](const std::array<Card, 5>& b5) {
    const BoardEval be(std::span<const Card>(b5.data(), 5));
    for (int i = 0; i < nl; ++i) {
      const int s = live_seats[size_t(i)];
      rk[size_t(s)] = be.rank(holes[size_t(s)]);
    }
    ++counts[ordering_key(rk, live_seats, nl)];
    ++total;
  });
  if (total == 0) return out;
  std::array<double, 10> sum{};
  for (const auto& [key, cnt] : counts) {
    const auto syn = ranks_from_ordering_key(key, live_seats, nl);
    const Settlement st = settle_pots(pi_eff, std::span<const HandRank>(syn.data(), size_t(n)), rake);
    for (int s = 0; s < n; ++s) sum[size_t(s)] += double(cnt) * st.net[size_t(s)];
  }
  for (int s = 0; s < n; ++s) out[size_t(s)] = sum[size_t(s)] / double(total);
  return out;
}

double compute_allin_adjusted_chips(const HandScoringInput& in) {
  if (!in.went_allin_before_river || in.allin_board_cards >= 5) return in.actual_hero_chips;
  if (in.num_seats <= 0 || in.num_seats > kMaxSeats) return in.actual_hero_chips;
  if (in.hero_seat < 0 || in.hero_seat >= in.num_seats) return in.actual_hero_chips;
  if (in.allin_board_cards < 0) return in.actual_hero_chips;

  const uint32_t all = (uint32_t{1} << in.num_seats) - 1u;
  const uint32_t live = all & ~in.final_folded_mask;
  const int nl = std::popcount(live);
  if (nl <= 1 || !((live >> in.hero_seat) & 1u)) return in.actual_hero_chips;

  PotInput pi;
  pi.num_seats = in.num_seats;
  pi.committed = in.final_committed;
  pi.dead = in.final_dead;
  pi.folded = in.final_folded_mask;
  pi.saw_flop = in.saw_flop;
  pi.players_saw_flop = in.players_saw_flop;
  pi.odd_chip_unit = std::max<int64_t>(1, in.odd_chip_unit);
  if (pi.saw_flop && pi.players_saw_flop < nl) pi.players_saw_flop = nl;
  if (pi.players_saw_flop > in.num_seats) pi.players_saw_flop = in.num_seats;

  const std::span<const Card> board(in.board5.data(), size_t(in.allin_board_cards));
  const auto nets = compute_exact_expected_net(in.num_seats, in.hole_combos, board, pi, in.rake);
  return nets[size_t(in.hero_seat)];
}

api::PracticeHandScore score_hand(const HandScoringInput& in, bool compute_aivat) {
  api::PracticeHandScore out;
  const double bb = (in.bb > 0) ? double(in.bb) : 1.0;

  out.actual_chips = in.actual_hero_chips;
  out.actual_bb = out.actual_chips / bb;
  out.was_allin_before_river = in.went_allin_before_river && in.allin_board_cards < 5;
  out.allin_adj_chips = compute_allin_adjusted_chips(in);
  out.allin_adj_bb = out.allin_adj_chips / bb;

  double ev_loss_sum = 0.0;
  bool any_ev_loss = false;
  for (const auto& d : in.hero_decisions) {
    if (d.has_ev_loss) {
      ev_loss_sum += d.ev_loss;
      any_ev_loss = true;
    }
  }
  out.has_ev_loss = any_ev_loss;
  out.total_ev_loss_chips = ev_loss_sum;
  out.total_ev_loss_bb = ev_loss_sum / bb;

  if (!compute_aivat) {
    out.has_aivat = false;
    out.aivat_correction_chips = 0.0;
    out.aivat_chips = out.actual_chips;
    out.aivat_bb = out.actual_bb;
    out.aivat_estimated = false;
    return out;
  }

  double corr = 0.0;

  // 1. Hole-card baseline correction: V_root(hero_combo) - E_deal[V_root].
  if (in.has_hole_baseline) {
    corr += (in.hero_hole_ev_chips - in.expected_hole_ev_chips);
  }

  // 2. All-in runout correction: exact mean 0 over all remaining board completions.
  if (out.was_allin_before_river) {
    corr += (in.actual_hero_chips - out.allin_adj_chips);
  }

  if (in.num_seats > 0 && in.num_seats <= kMaxSeats && in.hero_seat >= 0 && in.hero_seat < in.num_seats) {
    const uint32_t all_seats_mask = (uint32_t{1} << in.num_seats) - 1u;
    std::array<Hole, kMaxSeats> holes{};
    CardMask all_holes_mask = 0;
    for (int s = 0; s < in.num_seats; ++s) {
      holes[size_t(s)] = combo_hole(int(in.hole_combos[size_t(s)]));
      all_holes_mask |= holes[size_t(s)].mask();
    }

    std::unordered_map<const Source*, std::array<int64_t, 10>> root_commit_cache;
    std::unordered_map<uint64_t, CompletionSet> comp_cache;

    // Lazily built deterministic preflop rollout board set (shared across all preflop bot decisions in this hand).
    CompletionSet preflop_comp;
    bool has_preflop_comp = false;
    auto get_preflop_comp = [&]() -> const CompletionSet& {
      if (!has_preflop_comp) {
        const int M = std::min(std::max(in.aivat_samples, 16), 256);
        preflop_comp.build_sampled(in.num_seats, in.hole_combos, all_seats_mask, M, in.scoring_seed);
        has_preflop_comp = true;
      }
      return preflop_comp;
    };

    auto get_board_comp = [&](std::span<const Card> board, uint32_t live_mask) -> const CompletionSet& {
      const uint64_t key = board_cache_key(board, live_mask);
      auto it = comp_cache.find(key);
      if (it == comp_cache.end()) {
        CompletionSet cs;
        cs.build_exact(in.num_seats, in.hole_combos, board, live_mask);
        it = comp_cache.emplace(key, std::move(cs)).first;
      }
      return it->second;
    };

    // 3. Chance events strictly before any all-in.
    for (size_t ei = 0; ei < in.chance_events.size(); ++ei) {
      const ChanceEvent& ev = in.chance_events[ei];
      const int nb_before = int(ev.board_before.size());
      if (out.was_allin_before_river && nb_before >= in.allin_board_cards) continue;
      if ((ev.folded_mask >> in.hero_seat) & 1u) continue;
      if (ev.dealt.empty()) continue;

      const uint32_t live_mask = all_seats_mask & ~ev.folded_mask;
      const int nl = std::popcount(live_mask);
      if (nl <= 1) continue;

      PotInput fallback_pi;
      fallback_pi.num_seats = in.num_seats;
      fallback_pi.committed = ev.committed;
      fallback_pi.dead = ev.dead;
      fallback_pi.folded = ev.folded_mask;
      fallback_pi.saw_flop = true;
      fallback_pi.odd_chip_unit = std::max<int64_t>(1, in.odd_chip_unit);
      fallback_pi.players_saw_flop =
          (nb_before >= 3 && in.saw_flop && in.players_saw_flop >= nl && in.players_saw_flop <= in.num_seats)
              ? in.players_saw_flop
              : nl;

      const Source* src = ev.source.get();
      const SourceMapInfo map = make_map_info(in.num_seats, src, ev.source_seats, ev.source_to_table_seat,
                                              ev.pre_root_committed, ev.dead, ev.is_projected_postflop, ev.suit_map,
                                              ev.folded_mask, root_commit_cache);

      CardMask used = all_holes_mask;
      for (Card c : ev.board_before) used |= card_bit(c);
      std::array<Card, kNumCards> rem{};
      int nr = 0;
      for (int c = 0; c < kNumCards; ++c) {
        if (!has_card(used, Card(c))) rem[size_t(nr++)] = Card(c);
      }

      if (nb_before == 4) {
        // Turn -> River: exact over all <= 44 river cards with exact known-hands river subtree walk.
        const Card actual_card = ev.dealt[0];
        std::array<Card, 5> b5{};
        for (int i = 0; i < 4; ++i) b5[size_t(i)] = ev.board_before[size_t(i)];

        double sum_v = 0.0;
        double v_actual = 0.0;
        bool found_actual = false;
        int count = 0;

        for (int r = 0; r < nr; ++r) {
          const Card c = rem[size_t(r)];
          b5[4] = c;
          const BoardEval be(std::span<const Card>(b5.data(), 5));
          std::array<HandRank, kMaxSeats> ranks{};
          for (int s = 0; s < in.num_seats; ++s) {
            if ((live_mask >> s) & 1u) ranks[size_t(s)] = be.rank(holes[size_t(s)]);
          }

          double v_c = 0.0;
          if (src) {
            const Card c_src = map_card(c, map.suit_map);
            const std::string cpath = src->chance_child_path(ev.path_before, std::span<const Card>(&c_src, 1));
            v_c = eval_river_subtree(src, cpath, map, in, ranks, fallback_pi, 0);
          } else {
            v_c = settle_pots(fallback_pi, ranks, in.rake).net[size_t(in.hero_seat)];
          }
          sum_v += v_c;
          ++count;
          if (c == actual_card) {
            v_actual = v_c;
            found_actual = true;
          }
        }
        if (count > 0 && found_actual) {
          corr += (v_actual - sum_v / double(count));
        }
      } else if (nb_before == 3) {
        // Flop -> Turn: exact over all <= 45 turn cards using exact 4-card completion values.
        const Card actual_card = ev.dealt[0];
        std::array<Card, 4> b4{};
        for (int i = 0; i < 3; ++i) b4[size_t(i)] = ev.board_before[size_t(i)];

        double sum_v = 0.0;
        double v_actual = 0.0;
        bool found_actual = false;
        int count = 0;

        for (int r = 0; r < nr; ++r) {
          const Card c = rem[size_t(r)];
          b4[3] = c;
          CompletionSet comp4;
          comp4.build_exact(in.num_seats, in.hole_combos, std::span<const Card>(b4.data(), 4), live_mask);

          double v_c = 0.0;
          if (src) {
            const Card c_src = map_card(c, map.suit_map);
            const std::string cpath = src->chance_child_path(ev.path_before, std::span<const Card>(&c_src, 1));
            v_c = eval_pre_river_node(src, cpath, map, in, 4, comp4, fallback_pi, false);
          } else {
            v_c = comp4.expected_net(fallback_pi, in.rake, in.hero_seat);
          }
          sum_v += v_c;
          ++count;
          if (c == actual_card) {
            v_actual = v_c;
            found_actual = true;
          }
        }
        if (count > 0 && found_actual) {
          corr += (v_actual - sum_v / double(count));
        }
      } else if (nb_before == 0 && ev.dealt.size() == 3 && nr >= 3) {
        // Preflop -> Flop: unbiased Monte Carlo control variate over K i.i.d. uniform 3-card flops.
        // E[V(actual_flop) - (1/K) sum_k V(sample_k)] == 0 identically for every K >= 1.
        bool use_source_postflop = false;
        if (src) {
          const SourceNode before_node = src->inspect(ev.path_before);
          use_source_postflop = before_node.status.ok() && before_node.has_postflop_child;
        }

        auto eval_flop3 = [&](const std::array<Card, 3>& f3) -> double {
          CompletionSet comp3;
          comp3.build_exact(in.num_seats, in.hole_combos, std::span<const Card>(f3.data(), 3), live_mask);
          if (use_source_postflop) {
            const std::array<Card, 3> f3_src{map_card(f3[0], map.suit_map), map_card(f3[1], map.suit_map),
                                             map_card(f3[2], map.suit_map)};
            const std::string cpath = src->chance_child_path(ev.path_before, std::span<const Card>(f3_src.data(), 3));
            return eval_pre_river_node(src, cpath, map, in, 3, comp3, fallback_pi, false);
          }
          return comp3.expected_net(fallback_pi, in.rake, in.hero_seat);
        };

        const std::array<Card, 3> actual_flop{ev.dealt[0], ev.dealt[1], ev.dealt[2]};
        const double v_actual = eval_flop3(actual_flop);

        const int K = std::min(std::max(in.aivat_samples, 16), 64);
        gs::mccfr::RngStream rng(in.scoring_seed, uint64_t(ei), kFlopSampleStream, gs::mccfr::RngPurpose::kValuePass);
        double sum_v = 0.0;
        for (int k = 0; k < K; ++k) {
          for (int i = 0; i < 3; ++i) {
            const int j = i + int(rng.below(uint32_t(nr - i)));
            std::swap(rem[size_t(i)], rem[size_t(j)]);
          }
          const std::array<Card, 3> sample_flop{rem[0], rem[1], rem[2]};
          sum_v += eval_flop3(sample_flop);
        }
        corr += (v_actual - sum_v / double(K));
      }
    }

    // 4. Bot decision events (ONLY bots — hero decisions are NEVER corrected).
    for (const BotDecisionEvent& be : in.bot_events) {
      if ((be.folded_mask >> in.hero_seat) & 1u) continue;
      const int k = int(be.child_paths.size());
      if (k <= 1 || int(be.probs.size()) != k) continue;
      if (be.chosen_index < 0 || be.chosen_index >= k) continue;
      const Source* src = be.source.get();
      if (!src) continue;

      double z = 0.0;
      for (int a = 0; a < k; ++a) {
        if (be.probs[size_t(a)] > 0.0f) z += double(be.probs[size_t(a)]);
      }
      // Pure action taken with probability 1 -> exact zero correction, skip tree walk.
      bool has_other_pos = false;
      for (int a = 0; a < k; ++a) {
        const double p = (z > 0.0) ? (std::max(0.0, double(be.probs[size_t(a)])) / z) : (1.0 / double(k));
        if (a != be.chosen_index && p > 0.0) {
          has_other_pos = true;
          break;
        }
      }
      if (!has_other_pos) continue;

      const SourceMapInfo map = make_map_info(in.num_seats, src, be.source_seats, be.source_to_table_seat,
                                              be.pre_root_committed, be.dead, be.is_projected_postflop, be.suit_map,
                                              be.folded_mask, root_commit_cache);

      const SourceNode dec_node = src->inspect(be.path);
      const int nb = int(be.board.size());
      PotInput fallback_pi;
      if (dec_node.status.ok()) {
        fallback_pi = pot_input_at_node(dec_node, map, in, nb);
      } else {
        fallback_pi.num_seats = in.num_seats;
        fallback_pi.committed = be.pre_root_committed;
        fallback_pi.dead = be.dead;
        fallback_pi.folded = be.folded_mask;
        fallback_pi.saw_flop = nb >= 3;
        fallback_pi.odd_chip_unit = std::max<int64_t>(1, in.odd_chip_unit);
        const int nl = std::popcount(all_seats_mask & ~be.folded_mask);
        fallback_pi.players_saw_flop = fallback_pi.saw_flop ? nl : 0;
      }

      const uint32_t live_mask = all_seats_mask & ~be.folded_mask;
      double v_chosen = 0.0;
      double v_mean = 0.0;

      if (nb == 5) {
        const BoardEval eval5(std::span<const Card>(be.board.data(), 5));
        std::array<HandRank, kMaxSeats> ranks{};
        for (int s = 0; s < in.num_seats; ++s) {
          if ((live_mask >> s) & 1u) ranks[size_t(s)] = eval5.rank(holes[size_t(s)]);
        }
        for (int a = 0; a < k; ++a) {
          const double p = (z > 0.0) ? (std::max(0.0, double(be.probs[size_t(a)])) / z) : (1.0 / double(k));
          if (!(p > 0.0) && a != be.chosen_index) continue;
          const double v_a = eval_river_subtree(src, be.child_paths[size_t(a)], map, in, ranks, fallback_pi, 0);
          v_mean += p * v_a;
          if (a == be.chosen_index) v_chosen = v_a;
        }
      } else {
        const CompletionSet& comp =
            (nb == 0) ? get_preflop_comp()
                      : get_board_comp(std::span<const Card>(be.board.data(), size_t(nb)), live_mask);
        for (int a = 0; a < k; ++a) {
          const double p = (z > 0.0) ? (std::max(0.0, double(be.probs[size_t(a)])) / z) : (1.0 / double(k));
          if (!(p > 0.0) && a != be.chosen_index) continue;
          const double v_a =
              eval_pre_river_node(src, be.child_paths[size_t(a)], map, in, nb, comp, fallback_pi, true);
          v_mean += p * v_a;
          if (a == be.chosen_index) v_chosen = v_a;
        }
      }

      corr += (v_chosen - v_mean);
    }
  }

  out.aivat_correction_chips = corr;
  out.aivat_chips = in.actual_hero_chips - corr;
  out.aivat_bb = out.aivat_chips / bb;
  out.has_aivat = true;
  out.aivat_estimated = in.aivat_estimated;
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// SessionAccumulator & aggregate_records
// ---------------------------------------------------------------------------------------------------------

void SessionAccumulator::OnlineStat::push(double x) {
  ++n;
  sum += x;
  const double delta = x - mean;
  mean += delta / double(n);
  const double delta2 = x - mean;
  m2 += delta * delta2;
}

api::MetricSummary SessionAccumulator::OnlineStat::to_summary() const {
  api::MetricSummary s;
  if (n == 0) return s;
  s.total_bb = sum;
  s.mean_bb100 = mean * 100.0;
  if (n >= 2) {
    const double var = std::max(0.0, m2 / double(n - 1));
    s.variance_bb2 = var;
    s.ci95_bb100 = 1.96 * std::sqrt(var / double(n)) * 100.0;
  }
  return s;
}

void SessionAccumulator::add_to_group(std::unordered_map<std::string, GroupBucket>& map, const std::string& key,
                                      const api::PracticeHandRecord& rec) {
  GroupBucket& b = map[key];
  ++b.hands;
  b.actual.push(rec.score.actual_bb);
  b.allin.push(rec.score.allin_adj_bb);
  b.aivat.push(rec.score.has_aivat ? rec.score.aivat_bb : rec.score.actual_bb);
  if (rec.score.has_ev_loss) b.total_ev_loss_bb += rec.score.total_ev_loss_bb;
}

api::BreakdownRowVec SessionAccumulator::finalize_groups(const std::unordered_map<std::string, GroupBucket>& map) {
  api::BreakdownRowVec rows;
  rows.reserve(map.size());
  for (const auto& [key, b] : map) {
    api::BreakdownRow row;
    row.key = key;
    row.hands = b.hands;
    row.actual = b.actual.to_summary();
    row.allin_adj = b.allin.to_summary();
    row.aivat = b.aivat.to_summary();
    row.ev_loss_bb100 = (b.hands > 0) ? (b.total_ev_loss_bb / double(b.hands)) * 100.0 : 0.0;
    rows.push_back(std::move(row));
  }
  std::sort(rows.begin(), rows.end(),
            [](const api::BreakdownRow& a, const api::BreakdownRow& b) { return a.key < b.key; });
  return rows;
}

void SessionAccumulator::add(const api::PracticeHandRecord& rec) {
  ++hands_;
  actual_.push(rec.score.actual_bb);
  allin_.push(rec.score.allin_adj_bb);
  aivat_.push(rec.score.has_aivat ? rec.score.aivat_bb : rec.score.actual_bb);
  if (rec.score.has_ev_loss) total_ev_loss_bb_ += rec.score.total_ev_loss_bb;
  if (rec.score.aivat_estimated) aivat_estimated_ = true;

  std::string seat_key;
  if (rec.hero_seat >= 0 && rec.hero_seat < int32_t(rec.seat_ids.size()) && !rec.seat_ids[size_t(rec.hero_seat)].empty()) {
    seat_key = rec.seat_ids[size_t(rec.hero_seat)];
  } else {
    seat_key = "seat_" + std::to_string(rec.hero_seat);
  }
  add_to_group(by_seat_, seat_key, rec);

  const std::string pot_key = rec.pot_type.empty() ? "unknown" : rec.pot_type;
  add_to_group(by_pot_type_, pot_key, rec);

  add_to_group(by_street_, final_street_name(rec), rec);
  add_to_group(by_source_, primary_source_key(rec), rec);
}

void SessionAccumulator::reset() {
  hands_ = 0;
  actual_ = {};
  allin_ = {};
  aivat_ = {};
  total_ev_loss_bb_ = 0.0;
  aivat_estimated_ = false;
  by_seat_.clear();
  by_pot_type_.clear();
  by_street_.clear();
  by_source_.clear();
}

api::PracticeSessionStats SessionAccumulator::summarize() const {
  api::PracticeSessionStats out;
  out.hands = hands_;
  out.actual = actual_.to_summary();
  out.allin_adj = allin_.to_summary();
  out.aivat = aivat_.to_summary();
  const double actual_var = out.actual.variance_bb2;
  const double aivat_var = out.aivat.variance_bb2;
  out.aivat_variance_factor = (aivat_var > 1e-12) ? (actual_var / aivat_var) : 1.0;
  out.total_ev_loss_bb = total_ev_loss_bb_;
  out.ev_loss_bb100 = (hands_ > 0) ? (total_ev_loss_bb_ / double(hands_)) * 100.0 : 0.0;
  out.aivat_estimated = aivat_estimated_;
  out.by_seat = finalize_groups(by_seat_);
  out.by_pot_type = finalize_groups(by_pot_type_);
  out.by_street = finalize_groups(by_street_);
  out.by_source = finalize_groups(by_source_);
  return out;
}

api::PracticeSessionStats aggregate_records(std::span<const api::PracticeHandRecord> records) {
  SessionAccumulator acc;
  for (const auto& rec : records) acc.add(rec);
  return acc.summarize();
}

}  // namespace gs::practice
