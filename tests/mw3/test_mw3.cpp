// Unit tests for exact 3-way NLHE postflop terminal evaluation, layout, and multithreaded DCFR solver.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "../test_framework.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/solver.hpp"
#include "gpusolver/mw3/terminal.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/tree_config.hpp"
#include "spot/multiway_tree.hpp"

namespace {

using namespace gs;
using namespace gs::mw3;

std::vector<Card> must_cards(std::string_view s) {
  auto parsed = parse_cards(s);
  CHECK(parsed.has_value());
  return *parsed;
}

std::array<Card, 5> must_board5(std::string_view s) {
  const std::vector<Card> v = must_cards(s);
  CHECK_EQ(v.size(), size_t{5});
  return {v[0], v[1], v[2], v[3], v[4]};
}

RakeRule make_rake(double rate, double cap = std::numeric_limits<double>::infinity()) {
  RakeRule r;
  r.rate = rate;
  r.cap = cap;
  r.no_flop_no_drop = true;
  return r;
}

spot::MultiwayConfig make_mw3_config(Street initial_street, int32_t pot, std::array<int32_t, 3> stacks,
                                     std::string_view bet, std::string_view raise) {
  spot::MultiwayConfig cfg;
  cfg.initial_street = initial_street;
  cfg.players = kPlayers;
  cfg.starting_pot = pot;
  cfg.stack[0] = stacks[0];
  cfg.stack[1] = stacks[1];
  cfg.stack[2] = stacks[2];
  const BetSizeOptions bso = BetSizeOptions::parse(bet, raise);
  for (int s = 0; s < kNumStreets; ++s) {
    for (int p = 0; p < kPlayers; ++p) {
      cfg.sizes[static_cast<size_t>(s)][static_cast<size_t>(p)] = bso;
    }
  }
  return cfg;
}

std::array<PrivateHands, kPlayers> make_private_hands(const std::array<std::string_view, kPlayers>& range_strs,
                                                      CardMask board_mask) {
  std::array<PrivateHands, kPlayers> out;
  for (int p = 0; p < kPlayers; ++p) {
    out[static_cast<size_t>(p)] = private_hands(Range::parse(range_strs[static_cast<size_t>(p)]), board_mask);
  }
  return out;
}

std::array<std::vector<Hole>, kPlayers> extract_holes(const std::array<PrivateHands, kPlayers>& ph) {
  return {ph[0].hands, ph[1].hands, ph[2].hands};
}

std::array<std::vector<float>, kPlayers> extract_weights(const std::array<PrivateHands, kPlayers>& ph) {
  return {ph[0].weights, ph[1].weights, ph[2].weights};
}

// Deterministic non-uniform weights / reaches in (0, 1] (with occasional zeros when allow_zero is true).
std::vector<float> make_nonuniform_vec(size_t n, uint32_t seed, bool allow_zero) {
  std::vector<float> v(n);
  uint32_t x = seed * 2654435761u + 17u;
  for (size_t i = 0; i < n; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (allow_zero && (i % 7 == 3)) {
      v[i] = 0.0f;
    } else {
      v[i] = 0.08f + 0.92f * (static_cast<float>(x & 0xFFFFu) / 65535.0f);
    }
  }
  return v;
}

template <class T>
bool bitwise_equal(const T& a, const T& b) {
  static_assert(std::is_trivially_copyable_v<T>);
  return std::memcmp(&a, &b, sizeof(T)) == 0;
}

void check_memory_estimate_eq(const Mw3MemoryEstimate& a, const Mw3MemoryEstimate& b) {
  for (int s = 0; s < kNumStreets; ++s) {
    CHECK_EQ(a.boards[static_cast<size_t>(s)], b.boards[static_cast<size_t>(s)]);
    CHECK_EQ(a.decisions[static_cast<size_t>(s)], b.decisions[static_cast<size_t>(s)]);
    CHECK_EQ(a.actions[static_cast<size_t>(s)], b.actions[static_cast<size_t>(s)]);
  }
  CHECK_EQ(a.template_nodes, b.template_nodes);
  CHECK_EQ(a.decision_instances, b.decision_instances);
  CHECK_EQ(a.terminal_instances, b.terminal_instances);
  for (int p = 0; p < kPlayers; ++p) {
    CHECK_EQ(a.strategy_stride[static_cast<size_t>(p)], b.strategy_stride[static_cast<size_t>(p)]);
  }
  CHECK_EQ(a.regret_bytes_f32, b.regret_bytes_f32);
  CHECK_EQ(a.cum_bytes_f32, b.cum_bytes_f32);
  CHECK_EQ(a.total_bytes_f32, b.total_bytes_f32);
  CHECK_EQ(a.total_bytes_c16, b.total_bytes_c16);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 1. Fold terminals on flop, turn, and river with non-uniform weights & folded seats vs brute-force oracle.

TEST(mw3_terminal_fold_matches_bruteforce) {
  const std::vector<Card> flop = must_cards("QsJh2h");
  const std::vector<Card> turn = must_cards("QsJh2h7c");
  const std::vector<Card> river = must_cards("QsJh2h7c4d");
  const std::array<CardMask, kNumStreets> street_masks = {mask_of(flop), mask_of(turn), mask_of(river)};

  const spot::MultiwayConfig cfg = make_mw3_config(Street::kFlop, 100, {150, 200, 250}, "50%", "a");
  const spot::MultiwayTree tree(cfg);

  // Ranges include 7x and 4x hands so some root hands become blocked on turn/river cards.
  auto ph = make_private_hands({"AA,QQ,77,AQs,76s,43s", "KK,JJ,44,KJs,87s,54s", "TT,99,77,JTs,97s,64s"},
                               street_masks[0]);
  for (int p = 0; p < kPlayers; ++p) {
    ph[static_cast<size_t>(p)].weights =
        make_nonuniform_vec(ph[static_cast<size_t>(p)].hands.size(), 100u + static_cast<uint32_t>(p), false);
  }
  const auto hands = extract_holes(ph);
  const auto weights = extract_weights(ph);
  const double scale = compute_num_combinations(hands, weights, street_masks[0]);
  CHECK(scale > 0.0);

  // Mid-tree reaches distinct from initial weights, including zeros.
  std::array<std::vector<float>, kPlayers> reaches;
  for (int p = 0; p < kPlayers; ++p) {
    reaches[static_cast<size_t>(p)] =
        make_nonuniform_vec(hands[static_cast<size_t>(p)].size(), 300u + static_cast<uint32_t>(p), true);
  }

  // Pick up to 2 fold terminals per street (preferring nodes with non-zero commitments from multiple seats).
  std::array<std::vector<uint32_t>, kNumStreets> fold_nodes;
  for (uint32_t n = 0; n < static_cast<uint32_t>(tree.size()); ++n) {
    const spot::MwNode& nd = tree.node(n);
    if (nd.kind != NodeKind::kFold) continue;
    auto& bucket = fold_nodes[static_cast<size_t>(street_index(nd.street))];
    const bool has_multi_commit = (nd.commit[0] > 0) + (nd.commit[1] > 0) + (nd.commit[2] > 0) >= 2;
    if (bucket.empty() || (bucket.size() == 1 && has_multi_commit)) {
      bucket.push_back(n);
    }
  }
  for (int s = 0; s < kNumStreets; ++s) {
    CHECK(!fold_nodes[static_cast<size_t>(s)].empty());
  }

  const std::array<Card, 5> river5 = must_board5("QsJh2h7c4d");
  const std::array<std::array<Card, 5>, 1> river_boards = {river5};
  const std::vector<Mw3BoardRanks> river_ranks = build_board_ranks(hands, river_boards);

  const std::array<RakeRule, 2> rakes = {make_rake(0.0), make_rake(0.05, 20.0)};
  Mw3TerminalWorkspace ws;

  for (int s = 0; s < kNumStreets; ++s) {
    const CardMask bmask = street_masks[static_cast<size_t>(s)];
    for (uint32_t node : fold_nodes[static_cast<size_t>(s)]) {
      CHECK_EQ(std::popcount(tree.live(node)), 1);
      for (const RakeRule& rake : rakes) {
        for (int trav = 0; trav < kPlayers; ++trav) {
          const Mw3PotDecomp decomp = Mw3PotDecomp::from_terminal(tree, node, trav, rake, scale);
          CHECK(decomp.is_fold_only());

          const size_t nt = hands[static_cast<size_t>(trav)].size();
          std::vector<float> fast_out(nt, -999.0f);
          std::vector<float> ref_out(nt, -999.0f);
          const float* ra = reaches[static_cast<size_t>(decomp.opp[0])].data();
          const float* rb = reaches[static_cast<size_t>(decomp.opp[1])].data();

          eval_mw3_fold(hands, bmask, decomp, ra, rb, fast_out.data(), ws);
          eval_mw3_bruteforce(tree, node, trav, rake, scale, hands, bmask, nullptr, ra, rb, ref_out.data());

          for (size_t i = 0; i < nt; ++i) {
            CHECK_NEAR(fast_out[i], ref_out[i], 1e-4);
            if ((hands[static_cast<size_t>(trav)][i].mask() & bmask) != 0) {
              CHECK_EQ(fast_out[i], 0.0f);
              CHECK_EQ(ref_out[i], 0.0f);
            }
          }

          if (s == street_index(Street::kRiver)) {
            std::vector<float> term_out(nt, -999.0f);
            eval_mw3_terminal(hands, river_ranks[0], decomp, ra, rb, term_out.data(), ws);
            for (size_t i = 0; i < nt; ++i) {
              CHECK_NEAR(term_out[i], ref_out[i], 1e-4);
            }
          }
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// 2. 2-way showdown on river with 3rd player folded (exact blocker removal, ties, rake).

TEST(mw3_terminal_two_way_with_blocker_matches_bruteforce) {
  const std::vector<Card> board = must_cards("AsKsQcJd2h");
  const std::array<Card, 5> b5 = must_board5("AsKsQcJd2h");
  const CardMask bmask = mask_of(board);

  const spot::MultiwayConfig cfg = make_mw3_config(Street::kRiver, 100, {150, 200, 250}, "50%", "a");
  const spot::MultiwayTree tree(cfg);

  // Ranges contain broadway straights (Tx), sets, and two-pairs to exercise ties + wins + losses.
  const auto ph = make_private_hands({"AA,KK,TT,ATs,KTs,T9s", "QQ,JJ,TT,QTs,JTs,T8s", "AA,QQ,99,ATs,QJs,T9s"}, bmask);
  const auto hands = extract_holes(ph);
  const auto weights = extract_weights(ph);
  const double scale = compute_num_combinations(hands, weights, bmask);
  CHECK(scale > 0.0);

  std::array<std::vector<float>, kPlayers> reaches;
  for (int p = 0; p < kPlayers; ++p) {
    reaches[static_cast<size_t>(p)] =
        make_nonuniform_vec(hands[static_cast<size_t>(p)].size(), 500u + static_cast<uint32_t>(p), true);
  }

  // Find one 2-way showdown terminal for each possible folded seat (0, 1, 2).
  std::array<uint32_t, kPlayers> two_way_node = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
  for (uint32_t n = 0; n < static_cast<uint32_t>(tree.size()); ++n) {
    const spot::MwNode& nd = tree.node(n);
    if (nd.kind != NodeKind::kShowdown) continue;
    const uint32_t live = tree.live(n);
    if (std::popcount(live) != 2) continue;
    for (int f = 0; f < kPlayers; ++f) {
      if ((live & (1u << f)) == 0 && two_way_node[static_cast<size_t>(f)] == UINT32_MAX) {
        two_way_node[static_cast<size_t>(f)] = n;
      }
    }
  }
  for (int f = 0; f < kPlayers; ++f) {
    CHECK(two_way_node[static_cast<size_t>(f)] != UINT32_MAX);
  }

  const std::array<std::array<Card, 5>, 1> boards = {b5};
  const std::vector<Mw3BoardRanks> ranks = build_board_ranks(hands, boards);
  const std::array<RakeRule, 2> rakes = {make_rake(0.0), make_rake(0.05, 25.0)};
  Mw3TerminalWorkspace ws;

  for (int folded_seat = 0; folded_seat < kPlayers; ++folded_seat) {
    const uint32_t node = two_way_node[static_cast<size_t>(folded_seat)];
    for (const RakeRule& rake : rakes) {
      for (int trav = 0; trav < kPlayers; ++trav) {
        const Mw3PotDecomp decomp = Mw3PotDecomp::from_terminal(tree, node, trav, rake, scale);
        CHECK(!decomp.has_three_way);
        if (trav == folded_seat) {
          CHECK(decomp.is_fold_only());
        } else {
          CHECK(decomp.has_two_way);
        }

        const size_t nt = hands[static_cast<size_t>(trav)].size();
        std::vector<float> fast_out(nt, -999.0f);
        std::vector<float> ref_out(nt, -999.0f);
        const float* ra = reaches[static_cast<size_t>(decomp.opp[0])].data();
        const float* rb = reaches[static_cast<size_t>(decomp.opp[1])].data();

        eval_mw3_terminal(hands, ranks[0], decomp, ra, rb, fast_out.data(), ws);
        eval_mw3_bruteforce(tree, node, trav, rake, scale, hands, bmask, &ranks[0], ra, rb, ref_out.data());

        for (size_t i = 0; i < nt; ++i) {
          CHECK_NEAR(fast_out[i], ref_out[i], 1e-4);
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// 3. 3-way showdown: unequal stacks (main pot + 2-way side pot), odd chips, ties (incl. royal flush board), rake.

TEST(mw3_terminal_three_way_showdown_ties_sidepots_rake) {
  // Odd starting pot (31) + stacks (10, 41, 100) => all-in main pot = 61 (odd!), 2-way side pot = 62.
  const spot::MultiwayConfig cfg = make_mw3_config(Street::kRiver, 31, {10, 41, 100}, "50%,a", "a");
  const spot::MultiwayTree tree(cfg);

  uint32_t sidepot_node = UINT32_MAX;
  uint32_t equal_node = UINT32_MAX;
  for (uint32_t n = 0; n < static_cast<uint32_t>(tree.size()); ++n) {
    const spot::MwNode& nd = tree.node(n);
    if (nd.kind != NodeKind::kShowdown || std::popcount(tree.live(n)) != 3) continue;
    if (sidepot_node == UINT32_MAX && nd.commit[0] == 10 && nd.commit[1] == 41 && nd.commit[2] == 41) {
      sidepot_node = n;
    }
    if (equal_node == UINT32_MAX && nd.commit[0] == 0 && nd.commit[1] == 0 && nd.commit[2] == 0) {
      equal_node = n;
    }
  }
  CHECK(sidepot_node != UINT32_MAX);
  CHECK(equal_node != UINT32_MAX);

  // Three distinct river boards: normal, board-plays Royal Flush (100% 3-way ties), and broadway tie-heavy board.
  const std::array<std::string_view, 3> board_strs = {"Kd9h5c3s2d", "AsKsQsJsTs", "AhKhQdJc9s"};
  const std::array<RakeRule, 3> rakes = {make_rake(0.0), make_rake(0.05, 5.0), make_rake(0.05, 100.0)};
  const std::array<uint32_t, 2> test_nodes = {sidepot_node, equal_node};

  Mw3TerminalWorkspace ws;

  for (size_t bi = 0; bi < board_strs.size(); ++bi) {
    const std::vector<Card> bvec = must_cards(board_strs[bi]);
    const std::array<Card, 5> b5 = must_board5(board_strs[bi]);
    const CardMask bmask = mask_of(bvec);

    const auto ph = make_private_hands({"AA,QQ,TT,ATs,T8s,76s", "KK,JJ,99,KTs,QTs,87s", "TT,88,66,JTs,T9s,AQs"}, bmask);
    const auto hands = extract_holes(ph);
    const auto weights = extract_weights(ph);
    const double scale = compute_num_combinations(hands, weights, bmask);
    CHECK(scale > 0.0);

    std::array<std::vector<float>, kPlayers> reaches;
    for (int p = 0; p < kPlayers; ++p) {
      reaches[static_cast<size_t>(p)] =
          make_nonuniform_vec(hands[static_cast<size_t>(p)].size(), 700u + static_cast<uint32_t>(bi * 10 + p), true);
    }

    const std::array<std::array<Card, 5>, 1> boards = {b5};
    const std::vector<Mw3BoardRanks> ranks = build_board_ranks(hands, boards);

    for (uint32_t node : test_nodes) {
      for (const RakeRule& rake : rakes) {
        for (int trav = 0; trav < kPlayers; ++trav) {
          const Mw3PotDecomp decomp = Mw3PotDecomp::from_terminal(tree, node, trav, rake, scale);
          CHECK(decomp.has_three_way);
          if (node == sidepot_node) {
            CHECK(decomp.has_two_way == (trav != 0));
          } else {
            CHECK(!decomp.has_two_way);
          }

          const size_t nt = hands[static_cast<size_t>(trav)].size();
          std::vector<float> fast_out(nt, -999.0f);
          std::vector<float> ref_out(nt, -999.0f);
          const float* ra = reaches[static_cast<size_t>(decomp.opp[0])].data();
          const float* rb = reaches[static_cast<size_t>(decomp.opp[1])].data();

          eval_mw3_terminal(hands, ranks[0], decomp, ra, rb, fast_out.data(), ws);
          eval_mw3_bruteforce(tree, node, trav, rake, scale, hands, bmask, &ranks[0], ra, rb, ref_out.data());

          for (size_t i = 0; i < nt; ++i) {
            CHECK_NEAR(fast_out[i], ref_out[i], 1e-4);
          }
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// 4. Checkdown-only tree on river and turn: EVs sum to starting_pot (- rake) and NashConv == 0.

TEST(mw3_solver_checkdown_ev_and_zero_sum) {
  auto run_checkdown = [](std::string_view board_str, Street st, double rake_rate, double rake_cap,
                          double expected_sum) {
    const std::vector<Card> board = must_cards(board_str);
    const spot::MultiwayConfig cfg = make_mw3_config(st, 100, {200, 200, 200}, "", "");
    const spot::MultiwayTree tree(cfg);
    auto ph = make_private_hands({"AA,QQ,AQs,JTs,87s", "KK,JJ,KQs,T9s,76s", "TT,99,AJs,QJs,65s"}, mask_of(board));

    Mw3SolverOptions opts;
    opts.use_isomorphism = true;
    opts.rake = make_rake(rake_rate, rake_cap);
    opts.num_threads = 2;

    Mw3Solver solver(tree, board, std::move(ph), opts);
    solver.iterate(1);

    const Mw3EvalResult ev = solver.evaluate();
    const double sum_cur = ev.current_values[0] + ev.current_values[1] + ev.current_values[2];
    CHECK_NEAR(sum_cur, expected_sum, 1e-3);
    CHECK_NEAR(ev.nash_conv, 0.0, 1e-6);
    CHECK_NEAR(ev.nash_conv_pct, 0.0, 1e-6);
    CHECK_NEAR(ev.mean_gain_pct, 0.0, 1e-6);

    const Mw3RootValues rv = solver.root_values();
    const double sum_gv = rv.game_value[0] + rv.game_value[1] + rv.game_value[2];
    CHECK_NEAR(sum_gv, expected_sum, 1e-3);
    for (int p = 0; p < kPlayers; ++p) {
      CHECK_NEAR(rv.game_value[static_cast<size_t>(p)], ev.current_values[static_cast<size_t>(p)], 1e-3);
    }
  };

  // River: unraked (sum = 100) and raked (5%, cap 3 => rake = 3, sum = 97).
  run_checkdown("QsJh2h7c4d", Street::kRiver, 0.0, std::numeric_limits<double>::infinity(), 100.0);
  run_checkdown("QsJh2h7c4d", Street::kRiver, 0.05, 3.0, 97.0);

  // Turn: unraked (sum = 100) and raked (5%, cap 4 => rake = 4, sum = 96).
  run_checkdown("QsJh2h7c", Street::kTurn, 0.0, std::numeric_limits<double>::infinity(), 100.0);
  run_checkdown("QsJh2h7c", Street::kTurn, 0.05, 4.0, 96.0);
}

// ---------------------------------------------------------------------------------------------------------
// 5. Real 3-way river convergence: medium ranges, unequal stacks (side pots), unraked & raked.

TEST(mw3_solver_river_convergence) {
  const std::vector<Card> board = must_cards("QsJh2h7c4d");
  const CardMask bmask = mask_of(board);

  // Unequal stacks {60, 140, 200} create a main pot with seat 0 and a 2-way side pot between seats 1 & 2.
  const spot::MultiwayConfig cfg = make_mw3_config(Street::kRiver, 100, {60, 140, 200}, "50%", "a");
  const spot::MultiwayTree tree(cfg);

  const auto ph = make_private_hands(
      {
          "QQ-77,AQo,AQs,KQs,QJs,JTs,A5s-A3s",
          "JJ-77,AJs,KJs,QJs,KQs,T9s,98s,87s,AJo",
          "AA-TT,AKs,AQs,AJs,KQs,QJs,JTs,T9s,98s,A5s-A4s",
      },
      bmask);
  for (int p = 0; p < kPlayers; ++p) {
    CHECK(ph[static_cast<size_t>(p)].size() >= 40 && ph[static_cast<size_t>(p)].size() <= 65);
  }

  // (a) Unraked
  {
    Mw3SolverOptions opts;
    opts.use_isomorphism = true;
    opts.num_threads = 2;
    Mw3Solver solver(tree, board, ph, opts);

    solver.iterate(1);
    const Mw3EvalResult ev_early = solver.evaluate();
    solver.iterate(249);
    const Mw3EvalResult ev_final = solver.evaluate();

    CHECK(ev_final.mean_gain_pct < 0.5);
    CHECK(ev_final.mean_gain_pct < ev_early.mean_gain_pct);
    const double sum_cur = ev_final.current_values[0] + ev_final.current_values[1] + ev_final.current_values[2];
    CHECK_NEAR(sum_cur, 100.0, 1e-2);
    for (int p = 0; p < kPlayers; ++p) {
      CHECK(ev_final.gains[static_cast<size_t>(p)] >= -1e-5);
    }
    const Mw3RootValues rv = solver.root_values();
    CHECK_NEAR(rv.game_value[0] + rv.game_value[1] + rv.game_value[2], 100.0, 1e-2);
  }

  // (b) Raked with cap = 5.0 on starting_pot = 100 (5% >= 5.0 at every terminal => expected_rake == 5.0 exactly)
  {
    Mw3SolverOptions opts;
    opts.use_isomorphism = true;
    opts.rake = make_rake(0.05, 5.0);
    opts.num_threads = 2;
    Mw3Solver solver(tree, board, ph, opts);

    solver.iterate(250);
    const Mw3EvalResult ev = solver.evaluate();

    CHECK(ev.mean_gain_pct < 0.5);
    const double sum_cur = ev.current_values[0] + ev.current_values[1] + ev.current_values[2];
    CHECK_NEAR(sum_cur, 95.0, 1e-2);
    const Mw3RootValues rv = solver.root_values();
    CHECK_NEAR(rv.game_value[0] + rv.game_value[1] + rv.game_value[2], 95.0, 1e-2);
  }

  // (c) Raked with variable rake across terminals (5%, cap = 12.0 => expected_rake in [5.0, 12.0])
  {
    Mw3SolverOptions opts;
    opts.use_isomorphism = true;
    opts.rake = make_rake(0.05, 12.0);
    opts.num_threads = 2;
    Mw3Solver solver(tree, board, ph, opts);

    solver.iterate(250);
    const Mw3EvalResult ev = solver.evaluate();
    const Mw3RootValues rv = solver.root_values();

    CHECK(ev.mean_gain_pct < 0.5);
    const double sum_cur = ev.current_values[0] + ev.current_values[1] + ev.current_values[2];
    const double sum_gv = rv.game_value[0] + rv.game_value[1] + rv.game_value[2];
    CHECK(sum_cur >= 88.0 - 1e-2 && sum_cur <= 95.0 + 1e-2);
    CHECK_NEAR(sum_cur, sum_gv, 1e-2);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 6. 3-way turn spot: convergence + iso=true vs iso=false equivalence on evaluate(), nash_conv, per-hand EVs.

TEST(mw3_solver_turn_convergence_and_iso) {
  // Ks7s2s5h has clubs and diamonds completely off-board => c <-> d suit symmetry with symmetric weights.
  const std::vector<Card> board = must_cards("Ks7s2s5h");
  const CardMask bmask = mask_of(board);

  const spot::MultiwayConfig cfg = make_mw3_config(Street::kTurn, 100, {200, 200, 200}, "50%", "a");
  const spot::MultiwayTree tree(cfg);

  const auto ph = make_private_hands({"AA,QQ,AQs,QJs,JTs", "JJ,TT,AJs,KQs,T9s", "KK,99,AKs,AQs,98s"}, bmask);
  for (int p = 0; p < kPlayers; ++p) {
    CHECK(ph[static_cast<size_t>(p)].size() >= 15 && ph[static_cast<size_t>(p)].size() <= 25);
  }

  Mw3SolverOptions opts_iso;
  opts_iso.use_isomorphism = true;
  opts_iso.num_threads = 2;

  Mw3SolverOptions opts_raw;
  opts_raw.use_isomorphism = false;
  opts_raw.num_threads = 2;

  Mw3Solver solver_iso(tree, board, ph, opts_iso);
  Mw3Solver solver_raw(tree, board, ph, opts_raw);

  // Confirm suit isomorphism actually collapsed river boards (35 vs 48).
  CHECK(solver_iso.layout().num_boards(Street::kRiver) < solver_raw.layout().num_boards(Street::kRiver));

  solver_iso.iterate(10);
  const Mw3EvalResult ev_early = solver_iso.evaluate();
  solver_iso.iterate(90);
  const Mw3EvalResult ev_iso = solver_iso.evaluate();

  solver_raw.iterate(100);
  const Mw3EvalResult ev_raw = solver_raw.evaluate();

  // NashConv drops cleanly over 100 iterations.
  CHECK(ev_iso.nash_conv < ev_early.nash_conv);
  CHECK(ev_iso.mean_gain_pct < 1.0);
  CHECK_NEAR(ev_iso.current_values[0] + ev_iso.current_values[1] + ev_iso.current_values[2], 100.0, 1e-3);

  // iso=true vs iso=false match on evaluate() and nash_conv.
  for (int p = 0; p < kPlayers; ++p) {
    const size_t sp = static_cast<size_t>(p);
    CHECK_NEAR(ev_iso.current_values[sp], ev_raw.current_values[sp], 1e-3);
    CHECK_NEAR(ev_iso.best_response_values[sp], ev_raw.best_response_values[sp], 1e-3);
    CHECK_NEAR(ev_iso.gains[sp], ev_raw.gains[sp], 1e-3);
  }
  CHECK_NEAR(ev_iso.nash_conv, ev_raw.nash_conv, 1e-3);

  // Per-hand root EVs match within 1e-3.
  const Mw3RootValues rv_iso = solver_iso.root_values();
  const Mw3RootValues rv_raw = solver_raw.root_values();
  for (int p = 0; p < kPlayers; ++p) {
    const size_t sp = static_cast<size_t>(p);
    CHECK_EQ(rv_iso.ev[sp].size(), rv_raw.ev[sp].size());
    for (size_t i = 0; i < rv_iso.ev[sp].size(); ++i) {
      CHECK_NEAR(rv_iso.ev[sp][i], rv_raw.ev[sp][i], 1e-3);
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// 7. 3-way flop spot: 1 vs 4 thread bitwise determinism, iso=true vs iso=false agreement, memory estimate match.

TEST(mw3_solver_flop_iso_and_thread_determinism) {
  // QsJh2h (two-tone): clubs & diamonds are off-board and symmetric under suit transposition c <-> d.
  const std::vector<Card> board = must_cards("QsJh2h");
  const CardMask bmask = mask_of(board);

  const spot::MultiwayConfig cfg = make_mw3_config(Street::kFlop, 100, {150, 150, 150}, "50%", "a");
  const spot::MultiwayTree tree(cfg);

  const auto ph = make_private_hands({"AA,QQ,AQs", "KK,JJ,KJs", "TT,AJs,KQs"}, bmask);
  for (int p = 0; p < kPlayers; ++p) {
    CHECK(ph[static_cast<size_t>(p)].size() >= 10 && ph[static_cast<size_t>(p)].size() <= 15);
  }

  const auto hands = extract_holes(ph);
  const auto weights = extract_weights(ph);

  // (c) estimate_mw3_memory matches Mw3Layout::memory() for both iso=true and iso=false.
  Mw3LayoutOptions lopts_iso;
  lopts_iso.use_isomorphism = true;
  Mw3LayoutOptions lopts_raw;
  lopts_raw.use_isomorphism = false;

  const Mw3MemoryEstimate est_iso = estimate_mw3_memory(tree, board, hands, weights, lopts_iso);
  const Mw3MemoryEstimate est_raw = estimate_mw3_memory(tree, board, hands, weights, lopts_raw);
  CHECK(est_iso.boards[1] < est_raw.boards[1]);
  CHECK(est_iso.boards[2] < est_raw.boards[2]);

  Mw3SolverOptions opts_1t;
  opts_1t.use_isomorphism = true;
  opts_1t.num_threads = 1;

  Mw3SolverOptions opts_4t;
  opts_4t.use_isomorphism = true;
  opts_4t.num_threads = 4;

  Mw3SolverOptions opts_raw;
  opts_raw.use_isomorphism = false;
  opts_raw.num_threads = 4;

  Mw3Solver solver_1t(tree, board, ph, opts_1t);
  Mw3Solver solver_4t(tree, board, ph, opts_4t);
  Mw3Solver solver_raw(tree, board, ph, opts_raw);

  check_memory_estimate_eq(est_iso, solver_1t.layout().memory());
  check_memory_estimate_eq(est_raw, solver_raw.layout().memory());

  constexpr int kIters = 15;
  solver_1t.iterate(kIters);
  solver_4t.iterate(kIters);
  solver_raw.iterate(kIters);

  const Mw3EvalResult ev_1t = solver_1t.evaluate();
  const Mw3EvalResult ev_4t = solver_4t.evaluate();
  const Mw3EvalResult ev_raw = solver_raw.evaluate();

  // (a) 1 thread vs 4 threads: bitwise identical evaluate() values and average strategies across every decision.
  for (int p = 0; p < kPlayers; ++p) {
    const size_t sp = static_cast<size_t>(p);
    CHECK(bitwise_equal(ev_1t.current_values[sp], ev_4t.current_values[sp]));
    CHECK(bitwise_equal(ev_1t.best_response_values[sp], ev_4t.best_response_values[sp]));
    CHECK(bitwise_equal(ev_1t.gains[sp], ev_4t.gains[sp]));
  }
  CHECK(bitwise_equal(ev_1t.nash_conv, ev_4t.nash_conv));
  CHECK(bitwise_equal(ev_1t.nash_conv_pct, ev_4t.nash_conv_pct));
  CHECK(bitwise_equal(ev_1t.mean_gain_pct, ev_4t.mean_gain_pct));

  const Mw3Layout& layout = solver_1t.layout();
  for (uint32_t n = 0; n < static_cast<uint32_t>(tree.size()); ++n) {
    const spot::MwNode& nd = tree.node(n);
    if (nd.kind != NodeKind::kDecision) continue;
    const int nb = layout.num_boards(nd.street);
    for (int b = 0; b < nb; ++b) {
      const std::vector<float> s1 = solver_1t.average_strategy(n, b);
      const std::vector<float> s4 = solver_4t.average_strategy(n, b);
      CHECK_EQ(s1.size(), s4.size());
      if (!s1.empty()) {
        CHECK_EQ(std::memcmp(s1.data(), s4.data(), s1.size() * sizeof(float)), 0);
      }
    }
  }

  // (b) iso=true vs iso=false agree on evaluate() and nash_conv.
  for (int p = 0; p < kPlayers; ++p) {
    const size_t sp = static_cast<size_t>(p);
    CHECK_NEAR(ev_4t.current_values[sp], ev_raw.current_values[sp], 1e-3);
    CHECK_NEAR(ev_4t.best_response_values[sp], ev_raw.best_response_values[sp], 1e-3);
    CHECK_NEAR(ev_4t.gains[sp], ev_raw.gains[sp], 1e-3);
  }
  CHECK_NEAR(ev_4t.nash_conv, ev_raw.nash_conv, 1e-3);
  CHECK_NEAR(ev_4t.mean_gain_pct, ev_raw.mean_gain_pct, 1e-2);

  // Root average strategy also agrees between iso=true and iso=false.
  const std::vector<float> root_iso = solver_4t.average_strategy(0, 0);
  const std::vector<float> root_raw = solver_raw.average_strategy(0, 0);
  CHECK_EQ(root_iso.size(), root_raw.size());
  for (size_t i = 0; i < root_iso.size(); ++i) {
    CHECK_NEAR(root_iso[i], root_raw[i], 1e-3);
  }
}
