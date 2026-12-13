// mw3_solve: Phase 0 memory estimation and Phase 1 multithreaded CPU DCFR CLI for exact 3-way NLHE postflop.
//
// Usage:
//   mw3_solve estimate [--street all|river|turn|flop]
//       Phase 0 size & memory report on QsJh2h (two-tone) and QsJh2d (rainbow) across river/turn/flop roots,
//       coarse 1-size (50%, raise all-in) vs 2-size (33%,75%, raise 3x), 97.5bb vs 30bb stacks, full vs
//       realistic 3-way SRP ranges, and iso=0 vs iso=1.
//
//   mw3_solve solve [options]
//       --board CARDS         3, 4, or 5 board cards (default: QsJh2h7c4d)
//       --pot N               starting pot in chips (default: 75)
//       --stacks S0,S1,S2     per-seat stacks behind in chips (default: 300,300,300)
//       --stack N             equal stack behind for all 3 seats
//       --bet SIZES           bet sizes for all streets (default: 50%)
//       --raise SIZES         raise sizes for all streets (default: a)
//       --flop-bet SIZES      flop bet sizes override
//       --turn-bet SIZES      turn bet sizes override
//       --river-bet SIZES     river bet sizes override
//       --flop-raise SIZES    flop raise sizes override
//       --turn-raise SIZES    turn raise sizes override
//       --river-raise SIZES   river raise sizes override
//       --r0 RANGE            seat 0 range (or "full"/"100%")
//       --r1 RANGE            seat 1 range (or "full"/"100%")
//       --r2 RANGE            seat 2 range (or "full"/"100%")
//       --rake PCT[,CAP]      rake percentage and optional chip cap (default: unraked)
//       --threads N           worker threads (0 = auto, default: 0)
//       --iso / --no-iso      enable/disable 3-player suit isomorphism (default: --iso)
//       --iters N             maximum DCFR iterations (default: 200)
//       --check-every N       evaluate NashConv every N iterations (default: 50)
//       --target PCT          stop early when mean_gain_pct <= PCT (default: 0 = off)
//       --max-raises N        optional per-street raise cap (-1 = unlimited, default: -1)

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/solver.hpp"
#include "gpusolver/mw3/terminal.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/tree_config.hpp"
#include "spot/multiway_tree.hpp"

namespace {

using Clock = std::chrono::steady_clock;

double elapsed_sec(Clock::time_point t0, Clock::time_point t1) {
  return std::chrono::duration<double>(t1 - t0).count();
}

constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
constexpr double kMiB = 1024.0 * 1024.0;

// Realistic 3-way SRP postflop ranges (postflop order: seat 0 = SB flat, seat 1 = BB defend, seat 2 = BTN open).
// Combo counts (pre-removal): SB ~220, BB ~310, BTN ~334 (post-flop-removal ~190-290 each).
constexpr std::string_view kDefaultSrpRange0 =
    "JJ-22,AQs-A2s,KQs-K9s,QJs-Q9s,JTs-J9s,T9s-65s,AQo-ATo,KQo-KJo";
constexpr std::string_view kDefaultSrpRange1 =
    "TT-22,AJs-A2s,KQs-K5s,QJs-Q7s,JTs-J7s,T9s-54s,T8s-75s,AJo-A9o,KQo-KTo,QJo-QTo,JTo";
constexpr std::string_view kDefaultSrpRange2 =
    "22+,A2s+,K8s+,Q8s+,J8s+,T8s+,97s+,86s+,75s+,65s,54s,ATo+,KTo+,QTo+,JTo";

gs::Range parse_range_arg(std::string_view text) {
  if (text == "full" || text == "FULL" || text == "100%" || text == "all" || text == "ALL") {
    return gs::Range::full();
  }
  return gs::Range::parse(text);
}

std::vector<gs::Card> parse_board_arg(std::string_view text) {
  auto parsed = gs::parse_cards(text);
  if (!parsed) {
    throw std::invalid_argument("invalid board cards: '" + std::string(text) + "'");
  }
  if (parsed->size() < 3 || parsed->size() > 5) {
    throw std::invalid_argument("board must have 3, 4, or 5 cards (got " + std::to_string(parsed->size()) + ")");
  }
  const gs::CardMask mask = gs::mask_of(*parsed);
  if (static_cast<size_t>(std::popcount(mask)) != parsed->size()) {
    throw std::invalid_argument("duplicate card on board: '" + std::string(text) + "'");
  }
  return *parsed;
}

gs::Street street_from_board(const std::vector<gs::Card>& board) {
  if (board.size() == 3) return gs::Street::kFlop;
  if (board.size() == 4) return gs::Street::kTurn;
  if (board.size() == 5) return gs::Street::kRiver;
  throw std::invalid_argument("board length must be 3, 4, or 5");
}

std::string board_to_string(const std::vector<gs::Card>& board) {
  std::string out;
  out.reserve(board.size() * 2);
  for (gs::Card c : board) out += gs::card_string(c);
  return out;
}

std::array<int32_t, 3> parse_stacks_arg(std::string_view s) {
  std::array<int32_t, 3> out{};
  size_t pos = 0;
  for (int i = 0; i < 3; ++i) {
    const size_t comma = s.find(',', pos);
    if (i < 2 && comma == std::string_view::npos) {
      throw std::invalid_argument("--stacks expects 3 comma-separated integers (S0,S1,S2)");
    }
    if (i == 2 && comma != std::string_view::npos) {
      throw std::invalid_argument("--stacks expects exactly 3 comma-separated integers (S0,S1,S2)");
    }
    const std::string tok(s.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
    char* end = nullptr;
    const long v = std::strtol(tok.c_str(), &end, 10);
    if (tok.empty() || !end || *end != '\0' || v < 0 || v > (1L << 29)) {
      throw std::invalid_argument("invalid stack value: '" + tok + "'");
    }
    out[static_cast<size_t>(i)] = static_cast<int32_t>(v);
    if (comma != std::string_view::npos) pos = comma + 1;
  }
  return out;
}

gs::RakeRule parse_rake_arg(std::string_view s) {
  gs::RakeRule r;
  const size_t comma = s.find(',');
  const std::string pct_str(s.substr(0, comma));
  char* end = nullptr;
  const double pct = std::strtod(pct_str.c_str(), &end);
  if (pct_str.empty() || !end || *end != '\0' || !std::isfinite(pct) || pct < 0.0 || pct > 100.0) {
    throw std::invalid_argument("invalid rake percentage: '" + pct_str + "'");
  }
  r.rate = pct / 100.0;
  if (comma != std::string_view::npos) {
    const std::string cap_str(s.substr(comma + 1));
    end = nullptr;
    const double cap = std::strtod(cap_str.c_str(), &end);
    if (cap_str.empty() || !end || *end != '\0' || !std::isfinite(cap) || cap < 0.0) {
      throw std::invalid_argument("invalid rake cap: '" + cap_str + "'");
    }
    r.cap = cap;
  } else {
    r.cap = std::numeric_limits<double>::infinity();
  }
  r.no_flop_no_drop = true;
  if (const std::string err = r.validate(); !err.empty()) {
    throw std::invalid_argument("invalid rake: " + err);
  }
  return r;
}

int parse_int_arg(const char* name, std::string_view s) {
  const std::string tok(s);
  char* end = nullptr;
  const long v = std::strtol(tok.c_str(), &end, 10);
  if (tok.empty() || !end || *end != '\0') {
    throw std::invalid_argument(std::string("invalid integer for ") + name + ": '" + tok + "'");
  }
  return static_cast<int>(v);
}

double parse_double_arg(const char* name, std::string_view s) {
  const std::string tok(s);
  char* end = nullptr;
  const double v = std::strtod(tok.c_str(), &end);
  if (tok.empty() || !end || *end != '\0' || !std::isfinite(v)) {
    throw std::invalid_argument(std::string("invalid number for ") + name + ": '" + tok + "'");
  }
  return v;
}

void print_usage() {
  std::fprintf(stderr,
               "Usage:\n"
               "  mw3_solve estimate [--street all|river|turn|flop]\n"
               "  mw3_solve solve [options]\n"
               "\n"
               "Solve options:\n"
               "  --board CARDS         3, 4, or 5 board cards (default: QsJh2h7c4d)\n"
               "  --pot N               starting pot in chips (default: 75)\n"
               "  --stacks S0,S1,S2     per-seat stacks behind (default: 300,300,300)\n"
               "  --stack N             equal stack behind for all 3 seats\n"
               "  --bet SIZES           bet sizes for all streets (default: 50%%)\n"
               "  --raise SIZES         raise sizes for all streets (default: a)\n"
               "  --flop-bet SIZES      flop bet sizes override\n"
               "  --turn-bet SIZES      turn bet sizes override\n"
               "  --river-bet SIZES     river bet sizes override\n"
               "  --flop-raise SIZES    flop raise sizes override\n"
               "  --turn-raise SIZES    turn raise sizes override\n"
               "  --river-raise SIZES   river raise sizes override\n"
               "  --r0 RANGE            seat 0 range (or 'full'/'100%%')\n"
               "  --r1 RANGE            seat 1 range (or 'full'/'100%%')\n"
               "  --r2 RANGE            seat 2 range (or 'full'/'100%%')\n"
               "  --rake PCT[,CAP]      rake percentage and optional chip cap\n"
               "  --threads N           worker threads (0 = auto)\n"
               "  --iso / --no-iso      3-player suit isomorphism (default: --iso)\n"
               "  --iters N             maximum DCFR iterations (default: 200)\n"
               "  --check-every N       evaluate every N iterations (default: 50)\n"
               "  --target PCT          stop when mean_gain_pct <= PCT (0 = off)\n"
               "  --max-raises N        per-street raise cap (-1 = unlimited)\n");
}

// ---------------------------------------------------------------------------------------------------------
// Subcommand 1: mw3_solve estimate (Phase 0 size / memory report)

struct EstimateTreeSpec {
  const char* label;
  const char* bet;
  const char* raise;
  int32_t pot;    // chips (1bb = 10 chips -> 7.5bb SRP pot = 75 chips)
  int32_t stack;  // chips (97.5bb = 975, 30bb = 300)
  int max_raises;
};

struct EstimateBoardSpec {
  gs::Street street;
  const char* texture;
  const char* cards;
};

int run_estimate(int argc, char** argv) {
  std::optional<gs::Street> filter_street;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      print_usage();
      return 0;
    } else if (arg == "--street" && i + 1 < argc) {
      const std::string_view v = argv[++i];
      if (v == "all") {
        filter_street.reset();
      } else if (v == "river") {
        filter_street = gs::Street::kRiver;
      } else if (v == "turn") {
        filter_street = gs::Street::kTurn;
      } else if (v == "flop") {
        filter_street = gs::Street::kFlop;
      } else {
        throw std::invalid_argument("unknown --street value: '" + std::string(v) + "'");
      }
    } else {
      throw std::invalid_argument("unknown estimate option: '" + std::string(arg) + "'");
    }
  }

  // 1bb = 10 chips: 3-way SRP starting pot = 7.5bb (75), stacks = 30bb (300) and 97.5bb (975).
  const std::array<EstimateTreeSpec, 4> tree_specs = {{
      {"1sz-30bb", "50%", "a", 75, 300, -1},
      {"1sz-97.5bb", "50%", "a", 75, 975, -1},
      {"2sz-30bb", "33%,75%", "3x", 75, 300, 2},
      {"2sz-97.5bb", "33%,75%", "3x", 75, 975, 2},
  }};

  const std::array<EstimateBoardSpec, 6> board_specs = {{
      {gs::Street::kRiver, "two-tone", "QsJh2h7c4d"},
      {gs::Street::kRiver, "rainbow", "QsJh2d7c4s"},
      {gs::Street::kTurn, "two-tone", "QsJh2h7c"},
      {gs::Street::kTurn, "rainbow", "QsJh2d7c"},
      {gs::Street::kFlop, "two-tone", "QsJh2h"},
      {gs::Street::kFlop, "rainbow", "QsJh2d"},
  }};

  const std::array<gs::Range, 3> full_ranges = {gs::Range::full(), gs::Range::full(), gs::Range::full()};
  const std::array<gs::Range, 3> srp_ranges = {
      gs::Range::parse(kDefaultSrpRange0),
      gs::Range::parse(kDefaultSrpRange1),
      gs::Range::parse(kDefaultSrpRange2),
  };

  struct RangeSet {
    const char* label;
    const std::array<gs::Range, 3>* ranges;
  };
  const std::array<RangeSet, 2> range_sets = {{
      {"srp", &srp_ranges},
      {"full", &full_ranges},
  }};

  std::printf("Phase 0: 3-Way Exact Postflop Size & Memory Estimate\n");
  std::printf("  1sz: bet=50%%, raise=all-in  |  2sz: bet=33%%,75%%, raise=3x (max_raises=2)\n");
  std::printf("  Pot=7.5bb (75), Stacks=30bb (300) / 97.5bb (975)\n");
  std::printf("  SRP combos (pre-removal): seat0=%d, seat1=%d, seat2=%d  |  Full: 1326 each\n\n",
              srp_ranges[0].num_combos(), srp_ranges[1].num_combos(), srp_ranges[2].num_combos());

  std::printf("%-6s %-10s %-8s %-11s %-4s %-3s %13s %12s %12s %12s %10s %10s\n", "Street", "Board", "Texture",
              "Tree", "Rng", "Iso", "Boards(F/T/R)", "TmplNodes", "DecInst", "TermInst", "f32 GiB", "c16 GiB");
  std::printf("%-6s %-10s %-8s %-11s %-4s %-3s %13s %12s %12s %12s %10s %10s\n", "------", "----------", "--------",
              "-----------", "----", "---", "-------------", "------------", "------------", "------------",
              "----------", "----------");

  constexpr int64_t kMaxTemplateNodes = 4'000'000;
  const std::array<gs::Street, 3> streets = {gs::Street::kRiver, gs::Street::kTurn, gs::Street::kFlop};

  for (gs::Street st : streets) {
    if (filter_street && *filter_street != st) continue;
    for (const EstimateTreeSpec& ts : tree_specs) {
      gs::spot::MultiwayConfig cfg;
      cfg.initial_street = st;
      cfg.players = gs::mw3::kPlayers;
      cfg.starting_pot = ts.pot;
      cfg.stack[0] = cfg.stack[1] = cfg.stack[2] = ts.stack;
      cfg.max_raises = {ts.max_raises, ts.max_raises, ts.max_raises};
      const gs::BetSizeOptions bso = gs::BetSizeOptions::parse(ts.bet, ts.raise);
      for (int s = 0; s < gs::kNumStreets; ++s) {
        for (int p = 0; p < gs::mw3::kPlayers; ++p) {
          cfg.sizes[static_cast<size_t>(s)][static_cast<size_t>(p)] = bso;
        }
      }

      const gs::spot::MwTreeCount cnt = gs::spot::count_multiway_nodes(cfg, kMaxTemplateNodes);
      if (cnt.exceeded) {
        std::printf("%-6s %-10s %-8s %-11s %-4s %-3s %13s %12s %12s %12s %10s %10s\n", gs::street_name(st), "-", "-",
                    ts.label, "-", "-", "-", ">4M(skipped)", "-", "-", "-", "-");
        continue;
      }
      const gs::spot::MultiwayTree tree(cfg);

      for (const EstimateBoardSpec& bs : board_specs) {
        if (bs.street != st) continue;
        const std::vector<gs::Card> board = parse_board_arg(bs.cards);
        const gs::CardMask bmask = gs::mask_of(board);

        for (const RangeSet& rs : range_sets) {
          std::array<std::vector<gs::Hole>, gs::mw3::kPlayers> hands;
          std::array<std::vector<float>, gs::mw3::kPlayers> weights;
          for (int p = 0; p < gs::mw3::kPlayers; ++p) {
            gs::PrivateHands ph = gs::private_hands((*rs.ranges)[static_cast<size_t>(p)], bmask);
            hands[static_cast<size_t>(p)] = std::move(ph.hands);
            weights[static_cast<size_t>(p)] = std::move(ph.weights);
          }

          for (int iso = 0; iso <= 1; ++iso) {
            gs::mw3::Mw3LayoutOptions lopts;
            lopts.use_isomorphism = (iso != 0);
            const gs::mw3::Mw3MemoryEstimate est =
                gs::mw3::estimate_mw3_memory(tree, board, hands, weights, lopts);

            char boards_buf[32];
            std::snprintf(boards_buf, sizeof(boards_buf), "%lld/%lld/%lld", static_cast<long long>(est.boards[0]),
                          static_cast<long long>(est.boards[1]), static_cast<long long>(est.boards[2]));

            std::printf("%-6s %-10s %-8s %-11s %-4s %-3d %13s %12lld %12lld %12lld %10.4f %10.4f\n",
                        gs::street_name(st), bs.cards, bs.texture, ts.label, rs.label, iso, boards_buf,
                        static_cast<long long>(est.template_nodes), static_cast<long long>(est.decision_instances),
                        static_cast<long long>(est.terminal_instances),
                        static_cast<double>(est.total_bytes_f32) / kGiB,
                        static_cast<double>(est.total_bytes_c16) / kGiB);
          }
        }
      }
    }
    std::printf("\n");
  }
  return 0;
}

// ---------------------------------------------------------------------------------------------------------
// Subcommand 2: mw3_solve solve [options]

struct SolveCli {
  std::string board = "QsJh2h7c4d";
  int32_t pot = 75;
  std::array<int32_t, 3> stacks = {300, 300, 300};
  std::string bet = "50%";
  std::string raise = "a";
  std::array<std::optional<std::string>, gs::kNumStreets> street_bet{};
  std::array<std::optional<std::string>, gs::kNumStreets> street_raise{};
  std::array<std::string, 3> ranges = {
      std::string(kDefaultSrpRange0),
      std::string(kDefaultSrpRange1),
      std::string(kDefaultSrpRange2),
  };
  gs::RakeRule rake{};
  int threads = 0;
  bool use_iso = true;
  int iters = 200;
  int check_every = 50;
  double target_pct = 0.0;
  int max_raises = -1;
};

int run_solve(int argc, char** argv) {
  SolveCli cli;
  auto need = [&](int& i, const char* flag) -> std::string_view {
    if (i + 1 >= argc) throw std::invalid_argument(std::string("missing argument for ") + flag);
    return argv[++i];
  };

  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      print_usage();
      return 0;
    } else if (arg == "--board") {
      cli.board = std::string(need(i, "--board"));
    } else if (arg == "--pot") {
      cli.pot = parse_int_arg("--pot", need(i, "--pot"));
    } else if (arg == "--stacks") {
      cli.stacks = parse_stacks_arg(need(i, "--stacks"));
    } else if (arg == "--stack") {
      const int32_t s = parse_int_arg("--stack", need(i, "--stack"));
      cli.stacks = {s, s, s};
    } else if (arg == "--bet") {
      cli.bet = std::string(need(i, "--bet"));
    } else if (arg == "--raise") {
      cli.raise = std::string(need(i, "--raise"));
    } else if (arg == "--flop-bet") {
      cli.street_bet[0] = std::string(need(i, "--flop-bet"));
    } else if (arg == "--turn-bet") {
      cli.street_bet[1] = std::string(need(i, "--turn-bet"));
    } else if (arg == "--river-bet") {
      cli.street_bet[2] = std::string(need(i, "--river-bet"));
    } else if (arg == "--flop-raise") {
      cli.street_raise[0] = std::string(need(i, "--flop-raise"));
    } else if (arg == "--turn-raise") {
      cli.street_raise[1] = std::string(need(i, "--turn-raise"));
    } else if (arg == "--river-raise") {
      cli.street_raise[2] = std::string(need(i, "--river-raise"));
    } else if (arg == "--r0") {
      cli.ranges[0] = std::string(need(i, "--r0"));
    } else if (arg == "--r1") {
      cli.ranges[1] = std::string(need(i, "--r1"));
    } else if (arg == "--r2") {
      cli.ranges[2] = std::string(need(i, "--r2"));
    } else if (arg == "--rake") {
      cli.rake = parse_rake_arg(need(i, "--rake"));
    } else if (arg == "--threads") {
      cli.threads = parse_int_arg("--threads", need(i, "--threads"));
    } else if (arg == "--iso") {
      cli.use_iso = true;
    } else if (arg == "--no-iso") {
      cli.use_iso = false;
    } else if (arg == "--iters") {
      cli.iters = parse_int_arg("--iters", need(i, "--iters"));
    } else if (arg == "--check-every") {
      cli.check_every = parse_int_arg("--check-every", need(i, "--check-every"));
    } else if (arg == "--target") {
      cli.target_pct = parse_double_arg("--target", need(i, "--target"));
    } else if (arg == "--max-raises") {
      cli.max_raises = parse_int_arg("--max-raises", need(i, "--max-raises"));
    } else {
      throw std::invalid_argument("unknown solve option: '" + std::string(arg) + "'");
    }
  }

  if (cli.iters < 0) throw std::invalid_argument("--iters must be >= 0");
  if (cli.target_pct < 0.0) throw std::invalid_argument("--target must be >= 0");

  const std::vector<gs::Card> board = parse_board_arg(cli.board);
  const gs::Street root_street = street_from_board(board);
  const gs::CardMask bmask = gs::mask_of(board);

  std::array<gs::PrivateHands, gs::mw3::kPlayers> private_h;
  for (int p = 0; p < gs::mw3::kPlayers; ++p) {
    const gs::Range r = parse_range_arg(cli.ranges[static_cast<size_t>(p)]);
    private_h[static_cast<size_t>(p)] = gs::private_hands(r, bmask);
  }

  gs::spot::MultiwayConfig cfg;
  cfg.initial_street = root_street;
  cfg.players = gs::mw3::kPlayers;
  cfg.starting_pot = cli.pot;
  cfg.stack[0] = cli.stacks[0];
  cfg.stack[1] = cli.stacks[1];
  cfg.stack[2] = cli.stacks[2];
  cfg.max_raises = {cli.max_raises, cli.max_raises, cli.max_raises};

  for (int s = 0; s < gs::kNumStreets; ++s) {
    const std::string& bs = cli.street_bet[static_cast<size_t>(s)] ? *cli.street_bet[static_cast<size_t>(s)] : cli.bet;
    const std::string& rs =
        cli.street_raise[static_cast<size_t>(s)] ? *cli.street_raise[static_cast<size_t>(s)] : cli.raise;
    const gs::BetSizeOptions bso = gs::BetSizeOptions::parse(bs, rs);
    for (int p = 0; p < gs::mw3::kPlayers; ++p) {
      cfg.sizes[static_cast<size_t>(s)][static_cast<size_t>(p)] = bso;
    }
  }

  const auto build_t0 = Clock::now();
  const gs::spot::MultiwayTree tree(cfg);

  gs::mw3::Mw3SolverOptions sopts;
  sopts.use_isomorphism = cli.use_iso;
  sopts.rake = cli.rake;
  sopts.num_threads = cli.threads;

  gs::mw3::Mw3Solver solver(tree, board, std::move(private_h), sopts);
  const auto build_t1 = Clock::now();
  const double build_s = elapsed_sec(build_t0, build_t1);

  const gs::mw3::Mw3Layout& layout = solver.layout();
  const gs::mw3::Mw3MemoryEstimate& mem = layout.memory();

  std::printf("mw3_solve: board=%s street=%s pot=%d stacks=%d,%d,%d iso=%d threads=%d",
              board_to_string(board).c_str(), gs::street_name(root_street), cli.pot, cli.stacks[0], cli.stacks[1],
              cli.stacks[2], cli.use_iso ? 1 : 0, solver.num_threads());
  if (cli.rake.raked()) {
    if (std::isfinite(cli.rake.cap)) {
      std::printf(" rake=%.2f%%,cap=%.2f", cli.rake.rate * 100.0, cli.rake.cap);
    } else {
      std::printf(" rake=%.2f%%,uncapped", cli.rake.rate * 100.0);
    }
  }
  std::printf("\n");

  std::printf("  hands: seat0=%d seat1=%d seat2=%d  (combos=%.0f)\n", solver.num_hands(0), solver.num_hands(1),
              solver.num_hands(2), solver.num_combinations());
  std::printf("  tree:  template_nodes=%zu  decisions(F/T/R)=%lld/%lld/%lld  boards(F/T/R)=%lld/%lld/%lld\n",
              tree.size(), static_cast<long long>(mem.decisions[0]), static_cast<long long>(mem.decisions[1]),
              static_cast<long long>(mem.decisions[2]), static_cast<long long>(mem.boards[0]),
              static_cast<long long>(mem.boards[1]), static_cast<long long>(mem.boards[2]));
  std::printf("  mem:   arena=%.4f GiB (%.2f MiB)  total=%.4f GiB  build_s=%.3f\n\n",
              static_cast<double>(solver.arena_bytes()) / kGiB, static_cast<double>(solver.arena_bytes()) / kMiB,
              static_cast<double>(solver.memory_bytes()) / kGiB, build_s);

  std::printf("%6s %8s %8s %9s %9s | %26s | %26s\n", "iter", "solve_s", "ms/it", "nash_pct", "mean_pct",
              "EV (s0 / s1 / s2)", "Gain (s0 / s1 / s2)");
  std::printf("%6s %8s %8s %9s %9s-+-%26s-+-%26s\n", "------", "--------", "--------", "---------", "---------",
              "--------------------------", "--------------------------");

  double solve_s = 0.0;
  int done = 0;
  gs::mw3::Mw3EvalResult last_eval{};

  auto print_check = [&](int it, const gs::mw3::Mw3EvalResult& ev) {
    const double ms_per_it = it > 0 ? (1000.0 * solve_s / static_cast<double>(it)) : 0.0;
    std::printf("%6d %8.3f %8.3f %8.4f%% %8.4f%% | %8.3f %8.3f %8.3f | %8.4f %8.4f %8.4f\n", it, solve_s, ms_per_it,
                ev.nash_conv_pct, ev.mean_gain_pct, ev.current_values[0], ev.current_values[1], ev.current_values[2],
                ev.gains[0], ev.gains[1], ev.gains[2]);
    std::fflush(stdout);
  };

  if (cli.iters == 0) {
    last_eval = solver.evaluate();
    print_check(0, last_eval);
  } else {
    while (done < cli.iters) {
      const int step = cli.check_every > 0 ? std::min(cli.check_every, cli.iters - done) : (cli.iters - done);
      const auto t0 = Clock::now();
      solver.iterate(step);
      const auto t1 = Clock::now();
      solve_s += elapsed_sec(t0, t1);
      done += step;

      last_eval = solver.evaluate();
      print_check(done, last_eval);

      if (cli.target_pct > 0.0 && last_eval.mean_gain_pct <= cli.target_pct) {
        break;
      }
    }
  }

  const uint64_t peak_rss = gs::platform::peak_rss_bytes();
  const double ev_sum = last_eval.current_values[0] + last_eval.current_values[1] + last_eval.current_values[2];
  const double ms_per_it = done > 0 ? (1000.0 * solve_s / static_cast<double>(done)) : 0.0;

  std::printf("\nSummary:\n");
  std::printf("  iters=%u  solve_s=%.3f  ms/it=%.3f  build_s=%.3f\n", solver.iterations(), solve_s, ms_per_it, build_s);
  std::printf("  nash_conv=%.6f chips (%.4f%% pot)  mean_gain_pct=%.4f%%\n", last_eval.nash_conv,
              last_eval.nash_conv_pct, last_eval.mean_gain_pct);
  for (int p = 0; p < gs::mw3::kPlayers; ++p) {
    std::printf("  seat %d: ev=%10.4f  br=%10.4f  gain=%10.6f\n", p, last_eval.current_values[static_cast<size_t>(p)],
                last_eval.best_response_values[static_cast<size_t>(p)], last_eval.gains[static_cast<size_t>(p)]);
  }
  std::printf("  ev_sum=%.4f (starting_pot=%d)\n", ev_sum, cli.pot);
  std::printf("  peak_rss_bytes=%llu (%.2f MiB / %.4f GiB)\n", static_cast<unsigned long long>(peak_rss),
              static_cast<double>(peak_rss) / kMiB, static_cast<double>(peak_rss) / kGiB);

  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 2) {
      print_usage();
      return 1;
    }
    const std::string_view cmd = argv[1];
    if (cmd == "--help" || cmd == "-h") {
      print_usage();
      return 0;
    } else if (cmd == "estimate") {
      return run_estimate(argc - 2, argv + 2);
    } else if (cmd == "solve") {
      return run_solve(argc - 2, argv + 2);
    } else {
      std::fprintf(stderr, "unknown subcommand: '%s'\n\n", argv[1]);
      print_usage();
      return 1;
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
