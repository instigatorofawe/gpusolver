// tree_info: build an action tree from a config and print node counts, the memory estimate, or a full
// line-by-line dump (the dump format is used to diff trees against postflop-solver; see docs/design/m2.md).
//
// Usage:
//   tree_info [--dump] [--f16] [--hands N0,N1] [--boards TURN,RIVER] [--max-rivers M] [--board CARDS]
//             [--chunk N] [--ring K] [--pl] [--repeat N]
//             <street f|t|r> <pot> <stack>
//             <flopBet> <flopRaise> <turnBet> <turnRaise> <riverBet> <riverRaise>
//             <addAllin> <forceAllin> <merge> [turnDonk] [riverDonk]
// Empty size strings are written as "". Example (the PLAN §3a "large" tree):
//   tree_info --hands 372,483 --board QsJh2h f 55 975 "33%,75%" 3x "50%,100%" 3x "50%,100%" 3x 1.5 0.15 0.1
// --pl builds the pot-limit tree (PL3). --repeat N times N builds of ActionTree and of count_tree_nodes and prints
// the median and the minimum per build (the PL3 bench check that tree building did not slow down).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/tree_layout.hpp"

namespace {

using namespace gs;

void walk(const ActionTree& t, uint32_t i, std::vector<std::string>& hist) {
  auto join = [&] {
    std::string s;
    for (const auto& h : hist) s += (s.empty() ? "" : " ") + h;
    return s;
  };
  const TreeNode& n = t.node(i);
  switch (n.kind) {
    case NodeKind::kFold:
    case NodeKind::kShowdown:
      std::printf("T [%s] bets %d %d\n", join().c_str(), n.commit[0], n.commit[1]);
      return;
    case NodeKind::kChance:
      if (n.runout) {  // postflop-solver keeps an all-in runout as one terminal
        std::printf("T [%s] bets %d %d\n", join().c_str(), n.commit[0], n.commit[1]);
        return;
      }
      std::printf("D [%s]\n", join().c_str());
      hist.push_back("/");
      walk(t, t.children(i)[0], hist);
      hist.pop_back();
      return;
    case NodeKind::kDecision: {
      std::string acts;
      for (uint32_t c : t.children(i)) acts += (acts.empty() ? "" : " ") + to_string(t.node(c).action);
      std::printf("N [%s] bets %d %d -> %s\n", join().c_str(), n.commit[0], n.commit[1], acts.c_str());
      for (uint32_t c : t.children(i)) {
        hist.push_back(to_string(t.node(c).action));
        walk(t, c, hist);
        hist.pop_back();
      }
      return;
    }
  }
}

double gib(size_t b) { return double(b) / double(size_t{1} << 30); }

}  // namespace

int main(int argc, char** argv) {
  bool dump = false, f16 = false, pl = false;
  int repeat = 0;
  std::array<int, 2> hands{372, 483};
  std::string board_str;
  int chunk = 0, ring = 0, max_rivers = 0;
  long long turn_boards = -1, river_boards = -1;
  std::vector<std::string> pos;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--dump"))
      dump = true;
    else if (!std::strcmp(argv[i], "--f16"))
      f16 = true;
    else if (!std::strcmp(argv[i], "--pl"))
      pl = true;
    else if (!std::strcmp(argv[i], "--repeat") && i + 1 < argc)
      repeat = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--hands") && i + 1 < argc)
      std::sscanf(argv[++i], "%d,%d", &hands[0], &hands[1]);
    else if (!std::strcmp(argv[i], "--board") && i + 1 < argc)
      board_str = argv[++i];
    else if (!std::strcmp(argv[i], "--chunk") && i + 1 < argc)
      chunk = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--max-rivers") && i + 1 < argc)
      max_rivers = std::atoi(argv[++i]);  // estimate: bound on rivers per turn card (ring slot sizing)
    else if (!std::strcmp(argv[i], "--ring") && i + 1 < argc)
      ring = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--boards") && i + 1 < argc)
      std::sscanf(argv[++i], "%lld,%lld", &turn_boards, &river_boards);
    else
      pos.push_back(argv[i]);
  }
  if (pos.size() < 12) {
    std::fprintf(stderr, "usage: see the header of bench/tree_info.cpp\n");
    return 2;
  }
  try {
    TreeConfig cfg;
    cfg.initial_street = pos[0] == "f" ? Street::kFlop : pos[0] == "t" ? Street::kTurn : Street::kRiver;
    cfg.starting_pot = std::stoi(pos[1]);
    cfg.effective_stack = std::stoi(pos[2]);
    cfg.set_sizes(Street::kFlop, BetSizeOptions::parse(pos[3], pos[4]));
    cfg.set_sizes(Street::kTurn, BetSizeOptions::parse(pos[5], pos[6]));
    cfg.set_sizes(Street::kRiver, BetSizeOptions::parse(pos[7], pos[8]));
    cfg.add_allin_threshold = std::stod(pos[9]);
    cfg.force_allin_threshold = std::stod(pos[10]);
    cfg.merging_threshold = std::stod(pos[11]);
    if (pos.size() > 12 && !pos[12].empty()) cfg.donk_sizes[1] = parse_bet_sizes(pos[12], false);
    if (pos.size() > 13 && !pos[13].empty()) cfg.donk_sizes[2] = parse_bet_sizes(pos[13], false);
    if (pl) cfg.limit = BetLimit::kPotLimit;
    if (repeat > 0) {
      auto time_ms = [&](auto&& fn) {
        std::vector<double> ms;
        for (int r = 0; r < repeat; ++r) {
          const auto t0 = std::chrono::steady_clock::now();
          fn();
          ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        std::sort(ms.begin(), ms.end());
        return std::pair<double, double>{ms[ms.size() / 2], ms.front()};
      };
      size_t nodes = 0;
      const auto build = time_ms([&] { nodes = ActionTree(cfg).size(); });
      const auto count = time_ms([&] { count_tree_nodes(cfg, int64_t(1) << 40); });
      std::printf("%s tree, %zu nodes, %d builds: ActionTree median %.3f ms (min %.3f), count_tree_nodes median "
                  "%.3f ms (min %.3f)\n",
                  pl ? "pot-limit" : "no-limit", nodes, repeat, build.first, build.second, count.first,
                  count.second);
      return 0;
    }
    ActionTree tree(cfg);
    if (dump) {
      std::vector<std::string> hist;
      walk(tree, 0, hist);
      return 0;
    }

    std::printf("template nodes: %zu (max depth %d)\n", tree.size(), tree.max_depth());
    for (int s = 0; s < kNumStreets; ++s)
      std::printf("  %-5s decision %5d  chance %4d  fold %5d  showdown %5d\n", street_name(Street(s)),
                  tree.count(Street(s), NodeKind::kDecision), tree.count(Street(s), NodeKind::kChance),
                  tree.count(Street(s), NodeKind::kFold), tree.count(Street(s), NodeKind::kShowdown));

    auto boards = default_board_counts(cfg.initial_street);
    if (turn_boards >= 0) boards[1] = turn_boards;  // e.g. isomorphism-reduced counts
    if (river_boards >= 0) boards[2] = river_boards;
    LayoutOptions lo;
    lo.chunk_size = chunk;
    lo.scratch_ring = ring;
    if (f16) lo.strategy_type = StorageType::kF16;
    const MemoryEstimate m = estimate_memory(tree, hands, boards, lo, max_rivers);
    std::printf("hands %d / %d (row stride %d floats); boards flop/turn/river = %lld / %lld / %lld\n",
                hands[0], hands[1], m.scratch_stride, (long long)boards[0], (long long)boards[1],
                (long long)boards[2]);
    std::printf("node instances: decision %lld, chance %lld, fold %lld, showdown %lld (river fold %lld)\n",
                (long long)m.instances[0], (long long)m.instances[1], (long long)m.instances[2],
                (long long)m.instances[3], (long long)m.river_fold_items);
    std::printf("memory (GiB): regrets %.3f  cum_strategy %.3f  scratch %.3f  total %.3f\n", gib(m.bytes[0]),
                gib(m.bytes[1]), gib(m.bytes[2]), gib(m.total_bytes));
    std::printf("  scratch by kind (GiB): decision %.3f  chance %.3f  fold %.3f  showdown %.3f\n",
                gib(m.scratch_by_kind[0]), gib(m.scratch_by_kind[1]), gib(m.scratch_by_kind[2]),
                gib(m.scratch_by_kind[3]));
    std::printf("  unpadded strategy+regret (postflop-solver-like accounting): %.3f GiB\n",
                gib(m.unpadded_strategy_bytes));

    if (!board_str.empty()) {
      auto board = parse_cards(board_str);
      if (!board) throw std::invalid_argument("bad --board");
      std::array<std::vector<Hole>, 2> hl;
      // Synthetic hand lists of the requested size: the first distinct combos that avoid the board.
      const CardMask dead = mask_of(*board);
      for (int p = 0; p < 2; ++p)
        for (int a = 0; a < kNumCards && int(hl[p].size()) < hands[p]; ++a)
          for (int b = a + 1; b < kNumCards && int(hl[p].size()) < hands[p]; ++b)
            if (!(Hole{Card(a), Card(b)}.mask() & dead)) hl[p].push_back(Hole{Card(a), Card(b)});
      TreeLayout layout(tree, *board, hl, lo);
      std::printf("layout: chunks %d, river boards %d (unique %zu), terminal batches %zu, arena %.3f GiB\n",
                  layout.num_chunks(), layout.num_boards(Street::kRiver), layout.unique_river_boards().size(),
                  layout.terminal_batches().size(), gib(layout.arena_bytes()));
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 0;
}
