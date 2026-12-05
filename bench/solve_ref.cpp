// solve_ref: run the reference CPU solver (cpu_ref, M3) on one spot, single-threaded.
//
//   solve_ref --board QsJh2h8d3c --pot 200 --stack 900 --river-bet "33%,75%" --river-raise 3x --iters 200
//   solve_ref --ref tests/data/pfs_ref/S1.pfsref --iters 100        (spot from a .pfsref header)
//
// Flags:
//   --ref FILE              take board, pot, stack, sizes, thresholds and ranges from a .pfsref header
//                           (combining it with any of the spot flags below is an error)
//   --board CARDS           3, 4 or 5 cards (sets the initial street)
//   --pot N --stack N       starting pot and effective stack (chips)
//   --{flop,turn,river}-{bet,raise} SIZES    both players (postflop-solver size syntax; "" = none)
//   --thresholds A,F,M      add-all-in, force-all-in, merging (default 1.5,0.15,0.1)
//   --oop-range R --ip-range R               default: the SRP ranges of tools/pfs_baseline/profile_flop.rs
//   --iters N               maximum iterations (default 100)
//   --target-pct X          stop once exploitability <= X % of the pot (checked every --every iterations,
//                           so it needs --every > 0)
//   --every N               exploitability report interval (default 10; 0 = only at the end)
//   --iso                   suit isomorphism at chance nodes
//   --chunk N --ring N      scratch layout (default 1 / 1; 0 / 0 = unpooled)
//   --f64                   f64 sweep terminal kernels (rounding like postflop-solver) instead of the f32 scan
//
// Prints "iter N  solve Xs  exploitability Y% pot" every --every iterations (like profile_flop.rs) and a
// summary with ms/iteration (solve only) and best-response time separately.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_ref.hpp"

namespace {

constexpr const char* kSrpOop =
    "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
constexpr const char* kSrpIp = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[noreturn]] void usage(const char* msg) {
  std::fprintf(stderr, "solve_ref: %s (see the comment at the top of bench/solve_ref.cpp)\n", msg);
  std::exit(2);
}

}  // namespace

int main(int argc, char** argv) {
  using namespace gs;
  std::string board_text, ref_path;
  int pot = 0, stack = 0, iters = 100, every = 10, chunk = 1, ring = 1;
  double target_pct = -1, add = 1.5, force = 0.15, merge = 0.1;
  bool iso = false, f64 = false;
  std::string bet[3], raise[3];
  bool have_size[3] = {};
  std::string range[2] = {kSrpOop, kSrpIp};
  std::string spot_flag;  // first flag that defines the spot (conflicts with --ref)

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) usage(("missing value for " + a).c_str());
      return argv[++i];
    };
    const char* streets[3] = {"flop", "turn", "river"};
    bool matched = false;
    for (int s = 0; s < 3 && !matched; ++s) {
      if (a == std::string("--") + streets[s] + "-bet") bet[s] = val(), have_size[s] = matched = true;
      else if (a == std::string("--") + streets[s] + "-raise") raise[s] = val(), have_size[s] = matched = true;
    }
    if (matched) {
      if (spot_flag.empty()) spot_flag = a;
      continue;
    }
    if (spot_flag.empty() && (a == "--board" || a == "--pot" || a == "--stack" || a == "--oop-range" ||
                              a == "--ip-range" || a == "--thresholds"))
      spot_flag = a;
    if (a == "--ref") ref_path = val();
    else if (a == "--board") board_text = val();
    else if (a == "--pot") pot = std::atoi(val().c_str());
    else if (a == "--stack") stack = std::atoi(val().c_str());
    else if (a == "--iters") iters = std::atoi(val().c_str());
    else if (a == "--every") every = std::atoi(val().c_str());
    else if (a == "--target-pct") target_pct = std::atof(val().c_str());
    else if (a == "--iso") iso = true;
    else if (a == "--f64") f64 = true;
    else if (a == "--chunk") chunk = std::atoi(val().c_str());
    else if (a == "--ring") ring = std::atoi(val().c_str());
    else if (a == "--oop-range") range[0] = val();
    else if (a == "--ip-range") range[1] = val();
    else if (a == "--thresholds") {
      if (std::sscanf(val().c_str(), "%lf,%lf,%lf", &add, &force, &merge) != 3) usage("bad --thresholds");
    } else usage(("unknown flag " + a).c_str());
  }

  if (!ref_path.empty() && !spot_flag.empty())
    usage(("--ref takes the whole spot from the file; drop " + spot_flag).c_str());
  if (target_pct > 0 && every <= 0)
    usage("--target-pct is checked every --every iterations; it needs --every > 0");

  try {
    TreeConfig cfg;
    std::vector<Card> board;
    if (!ref_path.empty()) {
      const PfsRef ref = read_pfsref(ref_path, /*with_nodes=*/false);
      cfg = ref.tree_config();
      board = ref.board;
      board_text = ref.board_text;
      range[0] = ref.range[0];
      range[1] = ref.range[1];
    } else {
      const auto b = parse_cards(board_text);
      if (!b || b->size() < 3 || b->size() > 5) usage("--board needs 3, 4 or 5 cards");
      if (pot <= 0 || stack <= 0) usage("--pot and --stack are required");
      board = *b;
      cfg.initial_street = Street(board.size() - 3);
      cfg.starting_pot = pot;
      cfg.effective_stack = stack;
      cfg.add_allin_threshold = add;
      cfg.force_allin_threshold = force;
      cfg.merging_threshold = merge;
      for (int s = street_index(cfg.initial_street); s < 3; ++s)
        if (have_size[s]) cfg.set_sizes(Street(s), BetSizeOptions::parse(bet[s], raise[s]));
    }

    const double t_setup = now();
    const ActionTree tree(cfg);
    std::array<PrivateHands, 2> hands;
    for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(range[p]), mask_of(board));
    RefSolverOptions opts;
    opts.use_isomorphism = iso;
    opts.chunk_size = chunk;
    opts.scratch_ring = ring;
    opts.f64_terminals = f64;
    RefSolver solver(tree, board, hands, opts);
    const auto& L = solver.layout();
    int instances = 0;
    for (uint32_t n = 0; n < tree.size(); ++n) instances += L.num_boards(tree.node(n).street);
    std::printf("board=%s pot=%d stack=%d hands oop=%d ip=%d | template nodes=%zu instances=%d river boards=%d "
                "(unique %zu) | iso=%d | arena %.1f MiB | setup %.2fs\n",
                board_text.c_str(), cfg.starting_pot, cfg.effective_stack, solver.num_hands(0), solver.num_hands(1),
                tree.size(), instances, L.num_boards(Street::kRiver), L.unique_river_boards().size(), int(iso),
                double(L.arena_bytes()) / (1 << 20), now() - t_setup);

    double solve_s = 0, br_s = 0, e_pct = 0;
    int br_calls = 0, done = 0;
    auto measure = [&]() {
      const double t = now();
      e_pct = solver.exploitability_pct();
      br_s += now() - t;
      ++br_calls;
    };
    for (int i = 0; i < iters; ++i) {
      const double t = now();
      solver.iterate(1);
      solve_s += now() - t;
      done = i + 1;
      if (every > 0 && done % every == 0) {
        measure();
        std::printf("  iter %5d  solve %7.2fs  exploitability %.3f%% pot\n", done, solve_s, e_pct);
        std::fflush(stdout);
        if (target_pct > 0 && e_pct <= target_pct) break;
      }
    }
    if (every <= 0 || done % every != 0) measure();
    const RootValues rv = solver.root_values();
    std::printf("iterations=%d solve=%.2fs (%.1f ms/iter) | exploitability=%.3f%% pot (%.4f chips) | "
                "best-response time total=%.2fs (%.1f ms/call) | game value oop=%.4f ip=%.4f\n",
                done, solve_s, 1e3 * solve_s / std::max(done, 1), e_pct, e_pct * cfg.starting_pot / 100.0, br_s,
                1e3 * br_s / std::max(br_calls, 1), rv.game_value[0], rv.game_value[1]);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "solve_ref: %s\n", e.what());
    return 1;
  }
  return 0;
}
