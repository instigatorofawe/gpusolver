// mw3_solve: Exact 3-way NLHE postflop CLI (memory estimation, CPU DCFR solve, and MC14 cross-check).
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
//       --c16 / --f32         16-bit compressed vs 32-bit float arena storage (default: --f32)
//       --iters N             maximum DCFR iterations (default: 200)
//       --check-every N       evaluate NashConv every N iterations (default: 50)
//       --target PCT          stop early when mean_gain_pct <= PCT (default: 0 = off)
//       --max-raises N        optional per-street raise cap (-1 = unlimited, default: -1)
//
//   mw3_solve compare-mc14 [options]
//       Side-by-side exact unabstracted NashConv comparison of Mw3Solver vs MC14 (FlopGame + ES-MCCFR).
//       --board CARDS         3, 4, or 5 board cards (default: QsJh2h7c4d)
//       --pot N               starting pot in chips (default: 75)
//       --stack N             equal stack behind for all 3 seats (default: 300)
//       --stacks S0,S1,S2     per-seat stacks behind in chips
//       --bet SIZES           bet sizes for all streets (default: 50%)
//       --raise SIZES         raise sizes for all streets (default: a)
//       --ranges R0;R1;R2     semicolon-separated 3-seat ranges
//       --abs SPEC            abstraction spec for MC14 (default: synthetic:mod:200,200,200)
//       --mw3-iters N         Mw3Solver DCFR iterations (default: 200)
//       --mc14-iters N        MC14 MCCFR iterations (default: 200000)
//       --threads N           worker threads (0 = auto, default: 0)
//       --seed S              RNG seed for MC14 (default: 1)
//       --c16 / --f32         arena storage mode for Mw3Solver (default: --f32)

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
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/solver.hpp"
#include "gpusolver/mw3/terminal.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_config.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/flop_game.hpp"
#include "spot/multiway_tree.hpp"
#include "spot/spot.hpp"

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

// Sensible 3-way river/turn ranges (~100-120 combos each post-removal) for fast MC14 cross-checks.
constexpr std::string_view kDefaultCompareRange0 =
    "QQ-55,AQs-A9s,KQs-KTs,QJs-QTs,JTs,T9s,98s,AQo-AJo,KQo";
constexpr std::string_view kDefaultCompareRange1 =
    "JJ-55,AJs-A8s,KQs-KTs,QJs-Q9s,JTs-J9s,T9s-87s,AJo,KQo";
constexpr std::string_view kDefaultCompareRange2 =
    "AA-66,AKs-A9s,KQs-KTs,QJs-QTs,JTs,T9s,98s,AKo-AQo,KQo";

uint64_t parse_u64_arg(const char* name, std::string_view s) {
  const std::string tok(s);
  if (tok.empty() || tok[0] == '-') {
    throw std::invalid_argument(std::string("invalid unsigned integer for ") + name + ": '" + tok + "'");
  }
  char* end = nullptr;
  const unsigned long long v = std::strtoull(tok.c_str(), &end, 10);
  if (!end || *end != '\0') {
    throw std::invalid_argument(std::string("invalid unsigned integer for ") + name + ": '" + tok + "'");
  }
  return static_cast<uint64_t>(v);
}

std::array<std::string, 3> parse_semicolon_ranges(std::string_view s) {
  std::array<std::string, 3> out;
  size_t pos = 0;
  for (int i = 0; i < 3; ++i) {
    const size_t sep = s.find(';', pos);
    if (i < 2 && sep == std::string_view::npos) {
      throw std::invalid_argument("--ranges expects 3 semicolon-separated ranges (R0;R1;R2)");
    }
    if (i == 2 && sep != std::string_view::npos) {
      throw std::invalid_argument("--ranges expects exactly 3 semicolon-separated ranges (R0;R1;R2)");
    }
    const std::string_view tok = s.substr(pos, sep == std::string_view::npos ? std::string_view::npos : sep - pos);
    if (tok.empty()) {
      throw std::invalid_argument("empty range in --ranges at seat " + std::to_string(i));
    }
    out[static_cast<size_t>(i)] = std::string(tok);
    if (sep != std::string_view::npos) pos = sep + 1;
  }
  return out;
}

void print_usage() {
  std::fprintf(stderr,
               "Usage:\n"
               "  mw3_solve estimate [--street all|river|turn|flop]\n"
               "  mw3_solve solve [options]\n"
               "  mw3_solve compare-mc14 [options]\n"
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
               "  --c16 / --f32         16-bit compressed vs 32-bit float storage (default: --f32)\n"
               "  --iters N             maximum DCFR iterations (default: 200)\n"
               "  --check-every N       evaluate every N iterations (default: 50)\n"
               "  --target PCT          stop when mean_gain_pct <= PCT (0 = off)\n"
               "  --max-raises N        per-street raise cap (-1 = unlimited)\n"
               "\n"
               "Compare-MC14 options:\n"
               "  --board CARDS         3, 4, or 5 board cards (default: QsJh2h7c4d)\n"
               "  --pot N               starting pot in chips (default: 75)\n"
               "  --stack N             equal stack behind for all 3 seats (default: 300)\n"
               "  --stacks S0,S1,S2     per-seat stacks behind\n"
               "  --bet SIZES           bet sizes for all streets (default: 50%%)\n"
               "  --raise SIZES         raise sizes for all streets (default: a)\n"
               "  --ranges R0;R1;R2     semicolon-separated 3-seat ranges\n"
               "  --abs SPEC            MC14 abstraction spec (default: synthetic:mod:200,200,200)\n"
               "  --mw3-iters N         Mw3Solver DCFR iterations (default: 200)\n"
               "  --mc14-iters N        MC14 MCCFR iterations (default: 200000)\n"
               "  --threads N           worker threads (0 = auto)\n"
               "  --seed S              RNG seed for MC14 (default: 1)\n"
               "  --c16 / --f32         arena storage mode for Mw3Solver (default: --f32)\n");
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
  bool use_c16 = false;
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
    } else if (arg == "--c16") {
      cli.use_c16 = true;
    } else if (arg == "--f32") {
      cli.use_c16 = false;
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
  sopts.compressed_16bit = cli.use_c16;
  sopts.rake = cli.rake;
  sopts.num_threads = cli.threads;

  gs::mw3::Mw3Solver solver(tree, board, std::move(private_h), sopts);
  const auto build_t1 = Clock::now();
  const double build_s = elapsed_sec(build_t0, build_t1);

  const gs::mw3::Mw3Layout& layout = solver.layout();
  const gs::mw3::Mw3MemoryEstimate& mem = layout.memory();
  const char* storage_str = solver.compressed_16bit() ? "c16" : "f32";

  std::printf("mw3_solve: board=%s street=%s pot=%d stacks=%d,%d,%d iso=%d storage=%s threads=%d",
              board_to_string(board).c_str(), gs::street_name(root_street), cli.pot, cli.stacks[0], cli.stacks[1],
              cli.stacks[2], cli.use_iso ? 1 : 0, storage_str, solver.num_threads());
  if (cli.rake.raked()) {
    if (std::isfinite(cli.rake.cap)) {
      std::printf(" rake=%.2f%%,cap=%.2f", cli.rake.rate * 100.0, cli.rake.cap);
    } else {
      std::printf(" rake=%.2f%%,uncapped", cli.rake.rate * 100.0);
    }
  }
  std::printf("\n");

  const uint64_t build_rss = gs::platform::peak_rss_bytes();
  std::printf("  hands: seat0=%d seat1=%d seat2=%d  (combos=%.0f)\n", solver.num_hands(0), solver.num_hands(1),
              solver.num_hands(2), solver.num_combinations());
  std::printf("  tree:  template_nodes=%zu  decisions(F/T/R)=%lld/%lld/%lld  boards(F/T/R)=%lld/%lld/%lld\n",
              tree.size(), static_cast<long long>(mem.decisions[0]), static_cast<long long>(mem.decisions[1]),
              static_cast<long long>(mem.decisions[2]), static_cast<long long>(mem.boards[0]),
              static_cast<long long>(mem.boards[1]), static_cast<long long>(mem.boards[2]));
  std::printf("  mem:   storage=%s  arena=%.2f MiB (%.4f GiB)  total=%.2f MiB (%.4f GiB)  rss=%.2f MiB  build_s=%.3f\n\n",
              storage_str, static_cast<double>(solver.arena_bytes()) / kMiB,
              static_cast<double>(solver.arena_bytes()) / kGiB, static_cast<double>(solver.memory_bytes()) / kMiB,
              static_cast<double>(solver.memory_bytes()) / kGiB, static_cast<double>(build_rss) / kMiB, build_s);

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
  std::printf("  storage=%s  arena=%.2f MiB  total=%.2f MiB  rss=%.2f MiB\n", storage_str,
              static_cast<double>(solver.arena_bytes()) / kMiB, static_cast<double>(solver.memory_bytes()) / kMiB,
              static_cast<double>(peak_rss) / kMiB);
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

// ---------------------------------------------------------------------------------------------------------
// Subcommand 3: mw3_solve compare-mc14 [options]

struct CompareMc14Cli {
  std::string board = "QsJh2h7c4d";
  int32_t pot = 75;
  std::array<int32_t, 3> stacks = {300, 300, 300};
  std::string bet = "50%";
  std::string raise = "a";
  std::array<std::string, 3> ranges = {
      std::string(kDefaultCompareRange0),
      std::string(kDefaultCompareRange1),
      std::string(kDefaultCompareRange2),
  };
  std::string abs_spec = "synthetic:mod:200,200,200";
  int mw3_iters = 200;
  uint64_t mc14_iters = 200000;
  int threads = 0;
  uint64_t seed = 1;
  bool use_c16 = false;
};

int run_compare_mc14(int argc, char** argv) {
  CompareMc14Cli cli;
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
    } else if (arg == "--stack") {
      const int32_t s = parse_int_arg("--stack", need(i, "--stack"));
      cli.stacks = {s, s, s};
    } else if (arg == "--stacks") {
      cli.stacks = parse_stacks_arg(need(i, "--stacks"));
    } else if (arg == "--bet") {
      cli.bet = std::string(need(i, "--bet"));
    } else if (arg == "--raise") {
      cli.raise = std::string(need(i, "--raise"));
    } else if (arg == "--ranges") {
      cli.ranges = parse_semicolon_ranges(need(i, "--ranges"));
    } else if (arg == "--abs") {
      cli.abs_spec = std::string(need(i, "--abs"));
    } else if (arg == "--mw3-iters") {
      cli.mw3_iters = parse_int_arg("--mw3-iters", need(i, "--mw3-iters"));
    } else if (arg == "--mc14-iters") {
      cli.mc14_iters = parse_u64_arg("--mc14-iters", need(i, "--mc14-iters"));
    } else if (arg == "--threads") {
      cli.threads = parse_int_arg("--threads", need(i, "--threads"));
    } else if (arg == "--seed") {
      cli.seed = parse_u64_arg("--seed", need(i, "--seed"));
    } else if (arg == "--c16") {
      cli.use_c16 = true;
    } else if (arg == "--f32") {
      cli.use_c16 = false;
    } else {
      throw std::invalid_argument("unknown compare-mc14 option: '" + std::string(arg) + "'");
    }
  }

  if (cli.mw3_iters < 0) throw std::invalid_argument("--mw3-iters must be >= 0");
  if (cli.pot <= 0) throw std::invalid_argument("--pot must be > 0");

  const std::vector<gs::Card> parsed_board = parse_board_arg(cli.board);
  const gs::Street root_street = street_from_board(parsed_board);

  // Build one canonical 3-way gs.spot/2 JSON so Mw3Solver and MC14 FlopGame share the EXACT same tree,
  // normalized board, ranges, pot, and stacks.
  nlohmann::json spot_doc;
  spot_doc["schema"] = "gs.spot/2";
  spot_doc["game"] = {{"variant", "nlhe"}, {"bb", 10}, {"chip_unit", 1}};
  constexpr std::array<const char*, 3> kSeatIds = {"SB", "BB", "BTN"};
  spot_doc["seats"] = nlohmann::json::array();
  for (int p = 0; p < gs::mw3::kPlayers; ++p) {
    spot_doc["seats"].push_back({
        {"id", kSeatIds[static_cast<size_t>(p)]},
        {"stack", cli.stacks[static_cast<size_t>(p)]},
        {"range", cli.ranges[static_cast<size_t>(p)]},
    });
  }
  spot_doc["start"] = {
      {"street", gs::street_name(root_street)},
      {"board", board_to_string(parsed_board)},
      {"pot", cli.pot},
  };
  nlohmann::json tree_doc = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st_name : {"flop", "turn", "river"}) {
    tree_doc["sizes"][st_name] = {
        {{"role", "OOP"}, {"bet", cli.bet}, {"raise", cli.raise}},
        {{"role", "MID"}, {"bet", cli.bet}, {"raise", cli.raise}},
        {{"role", "IP"}, {"bet", cli.bet}, {"raise", cli.raise}},
    };
  }
  spot_doc["tree"] = tree_doc;

  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(spot_doc.dump());
  const gs::spot::MultiwayTree tree(ms.tree);
  const gs::CardMask bmask = gs::mask_of(ms.board);

  std::array<gs::PrivateHands, gs::mw3::kPlayers> private_h;
  for (int p = 0; p < gs::mw3::kPlayers; ++p) {
    private_h[static_cast<size_t>(p)] = gs::private_hands(ms.ranges[static_cast<size_t>(p)], bmask);
  }

  std::printf("compare-mc14: board=%s street=%s pot=%d stacks=%d,%d,%d bet=%s raise=%s\n",
              board_to_string(ms.board).c_str(), gs::street_name(root_street), ms.tree.starting_pot, ms.tree.stack[0],
              ms.tree.stack[1], ms.tree.stack[2], cli.bet.c_str(), cli.raise.c_str());
  std::printf("  hands: seat0=%d seat1=%d seat2=%d  template_nodes=%zu  abs=%s\n", private_h[0].size(),
              private_h[1].size(), private_h[2].size(), tree.size(), cli.abs_spec.c_str());
  std::printf("  config: mw3_iters=%d (%s)  mc14_iters=%llu  threads=%d  seed=%llu\n\n", cli.mw3_iters,
              cli.use_c16 ? "c16" : "f32", static_cast<unsigned long long>(cli.mc14_iters), cli.threads,
              static_cast<unsigned long long>(cli.seed));
  std::fflush(stdout);

  // 1. Solve with Mw3Solver
  gs::mw3::Mw3SolverOptions mw3_opts;
  mw3_opts.use_isomorphism = true;
  mw3_opts.compressed_16bit = cli.use_c16;
  mw3_opts.num_threads = cli.threads;

  const auto mw3_t0 = Clock::now();
  gs::mw3::Mw3Solver mw3_solver(tree, ms.board, private_h, mw3_opts);
  if (cli.mw3_iters > 0) mw3_solver.iterate(cli.mw3_iters);
  const auto mw3_t1 = Clock::now();
  const gs::mw3::Mw3EvalResult mw3_eval = mw3_solver.evaluate();
  const auto mw3_t2 = Clock::now();
  const double mw3_solve_s = elapsed_sec(mw3_t0, mw3_t1);
  const double mw3_eval_s = elapsed_sec(mw3_t1, mw3_t2);

  // 2. Train MC14 (FlopGame + ES-MCCFR Trainer with linear epoch discounting)
  namespace nlhe = gs::mccfr::nlhe;
  const auto bk = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(cli.abs_spec));
  const nlhe::FlopGame mc14_game(ms, bk, nlhe::FlopGame::Classes::kBuckets);

  gs::ThreadPoolOptions pool_opts;
  pool_opts.num_threads = cli.threads > 0 ? cli.threads : gs::default_thread_count();
  gs::ThreadPool pool(pool_opts);

  gs::mccfr::TrainerOptions tr_opts;
  tr_opts.mode = gs::mccfr::Mode::kHogwild;
  tr_opts.seed = cli.seed;
  tr_opts.pass_every = 0;  // FlopGame uses AverageKind::kSwa at every decision node
  uint64_t mc14_rounds = 0;
  if (cli.mc14_iters == 0) {
    tr_opts.iterations_per_round = 1;
    tr_opts.epoch_iterations = 1;
    mc14_rounds = 0;
  } else {
    mc14_rounds = std::max<uint64_t>(1, (cli.mc14_iters + 3999) / 4000);
    tr_opts.iterations_per_round = (cli.mc14_iters + mc14_rounds - 1) / mc14_rounds;
    tr_opts.epoch_iterations = tr_opts.iterations_per_round;
  }

  const auto mc14_t0 = Clock::now();
  gs::mccfr::Trainer<nlhe::FlopGame> trainer(mc14_game, tr_opts, pool);
  if (mc14_rounds > 0) trainer.run_rounds(mc14_rounds);
  const auto mc14_t1 = Clock::now();
  const double mc14_train_s = elapsed_sec(mc14_t0, mc14_t1);

  // Sampled best response estimate on 4096 deals
  constexpr uint64_t kSampledDeals = 4096;
  const nlhe::SampledFlopGame sampled_game(mc14_game, kSampledDeals, cli.seed + 7919);
  const gs::mccfr::ExactResult mc14_sampled = gs::mccfr::evaluate_exact(
      sampled_game, [&](uint32_t node, uint32_t cls, double* out) { trainer.average_strategy(node, cls, out); });
  const auto mc14_t2 = Clock::now();
  const double mc14_sample_s = elapsed_sec(mc14_t1, mc14_t2);

  // 3. Load MC14's bucketed average strategy into a fresh non-isomorphic Mw3Solver for exact unabstracted evaluation.
  //    Using use_isomorphism = false ensures every board gets its exact MC14 bucketed strategy (even if an abstraction
  //    is not suit-invariant).
  gs::mw3::Mw3SolverOptions eval_opts;
  eval_opts.use_isomorphism = false;
  eval_opts.compressed_16bit = false;
  eval_opts.num_threads = cli.threads;

  const auto load_t0 = Clock::now();
  gs::mw3::Mw3Solver mc14_eval_solver(tree, ms.board, private_h, eval_opts);
  const gs::mw3::Mw3Layout& eval_layout = mc14_eval_solver.layout();

  std::array<std::vector<uint32_t>, gs::kNumStreets> street_dec_nodes;
  for (uint32_t node = 0; node < static_cast<uint32_t>(tree.size()); ++node) {
    const gs::spot::MwNode& nd = tree.node(node);
    if (nd.kind == gs::NodeKind::kDecision) {
      street_dec_nodes[static_cast<size_t>(gs::street_index(nd.street))].push_back(node);
    }
  }

  constexpr std::array<gs::Street, gs::kNumStreets> kAllStreets = {gs::Street::kFlop, gs::Street::kTurn,
                                                                   gs::Street::kRiver};
  std::array<uint16_t, gs::kNumCombos> bkt_buf{};
  std::vector<double> row;
  std::vector<float> strat;

  for (int s = gs::street_index(root_street); s < gs::kNumStreets; ++s) {
    const gs::Street st = kAllStreets[static_cast<size_t>(s)];
    const auto& nodes = street_dec_nodes[static_cast<size_t>(s)];
    if (nodes.empty()) continue;
    const int nb = eval_layout.num_boards(st);
    for (int b = 0; b < nb; ++b) {
      const gs::mw3::Mw3BoardInstance& bi = eval_layout.board(st, b);
      bk->board_buckets(std::span<const gs::Card>(bi.cards.data(), bi.num_cards), bkt_buf);
      for (uint32_t node : nodes) {
        const gs::spot::MwNode& nd = tree.node(node);
        const int actor = static_cast<int>(nd.player);
        const int k = static_cast<int>(nd.num_children);
        const auto& actor_hands = mc14_eval_solver.hands(actor);
        const int nh = static_cast<int>(actor_hands.size());
        row.resize(static_cast<size_t>(k));
        strat.resize(static_cast<size_t>(k) * static_cast<size_t>(nh));
        const float unif = 1.0f / static_cast<float>(k);
        for (int i = 0; i < nh; ++i) {
          const uint16_t bkt = bkt_buf[static_cast<size_t>(gs::combo_index(actor_hands[static_cast<size_t>(i)]))];
          if (bkt == gs::cardabs::kNoBucket) {
            for (int a = 0; a < k; ++a) {
              strat[static_cast<size_t>(a) * static_cast<size_t>(nh) + static_cast<size_t>(i)] = unif;
            }
          } else {
            trainer.average_strategy(node, bkt, row.data());
            for (int a = 0; a < k; ++a) {
              strat[static_cast<size_t>(a) * static_cast<size_t>(nh) + static_cast<size_t>(i)] =
                  static_cast<float>(row[static_cast<size_t>(a)]);
            }
          }
        }
        mc14_eval_solver.set_average_strategy(node, b, strat.data());
      }
    }
  }

  const gs::mw3::Mw3EvalResult mc14_exact = mc14_eval_solver.evaluate();
  const auto load_t1 = Clock::now();
  const double mc14_exact_eval_s = elapsed_sec(load_t0, load_t1);

  const double pot = static_cast<double>(ms.tree.starting_pot);
  std::array<double, 3> sampled_gains{};
  for (int p = 0; p < gs::mw3::kPlayers; ++p) {
    sampled_gains[static_cast<size_t>(p)] =
        mc14_sampled.best_response[static_cast<size_t>(p)] - mc14_sampled.value[static_cast<size_t>(p)];
  }
  const double sampled_nc_pct = 100.0 * mc14_sampled.nash_conv / pot;
  const double sampled_mean_pct = 100.0 * (mc14_sampled.nash_conv / 3.0) / pot;

  double max_ev_diff_vs_mw3 = 0.0;
  double max_ev_diff_sampled = 0.0;
  for (int p = 0; p < gs::mw3::kPlayers; ++p) {
    const size_t sp = static_cast<size_t>(p);
    max_ev_diff_vs_mw3 = std::max(max_ev_diff_vs_mw3, std::fabs(mc14_exact.current_values[sp] - mw3_eval.current_values[sp]));
    max_ev_diff_sampled =
        std::max(max_ev_diff_sampled, std::fabs(mc14_sampled.value[sp] - mc14_exact.current_values[sp]));
  }

  std::printf("%-24s %9s %9s | %26s | %26s | %8s\n", "Method", "NashConv%", "MeanGain%", "EV (s0 / s1 / s2)",
              "Gain (s0 / s1 / s2)", "Time (s)");
  std::printf("%-24s %9s %9s-+-%26s-+-%26s-+-%8s\n", "------------------------", "---------", "---------",
              "--------------------------", "--------------------------", "--------");
  std::printf("%-24s %8.4f%% %8.4f%% | %8.3f %8.3f %8.3f | %8.4f %8.4f %8.4f | %8.3f\n",
              cli.use_c16 ? "Mw3Solver (c16, exact)" : "Mw3Solver (f32, exact)", mw3_eval.nash_conv_pct,
              mw3_eval.mean_gain_pct, mw3_eval.current_values[0], mw3_eval.current_values[1],
              mw3_eval.current_values[2], mw3_eval.gains[0], mw3_eval.gains[1], mw3_eval.gains[2], mw3_solve_s);
  std::printf("%-24s %8.4f%% %8.4f%% | %8.3f %8.3f %8.3f | %8.4f %8.4f %8.4f | %8.3f\n", "MC14 (sampled 4096)",
              sampled_nc_pct, sampled_mean_pct, mc14_sampled.value[0], mc14_sampled.value[1], mc14_sampled.value[2],
              sampled_gains[0], sampled_gains[1], sampled_gains[2], mc14_train_s);
  std::printf("%-24s %8.4f%% %8.4f%% | %8.3f %8.3f %8.3f | %8.4f %8.4f %8.4f | %8.3f\n", "MC14 (exact unabstract.)",
              mc14_exact.nash_conv_pct, mc14_exact.mean_gain_pct, mc14_exact.current_values[0],
              mc14_exact.current_values[1], mc14_exact.current_values[2], mc14_exact.gains[0], mc14_exact.gains[1],
              mc14_exact.gains[2], mc14_train_s);

  std::printf("\nComparison summary:\n");
  std::printf("  mw3_iters=%u  mc14_iters=%llu (rounds=%llu x %llu)\n", mw3_solver.iterations(),
              static_cast<unsigned long long>(trainer.iteration()), static_cast<unsigned long long>(mc14_rounds),
              static_cast<unsigned long long>(tr_opts.iterations_per_round));
  std::printf("  max |EV_mc14_exact - EV_mw3|         = %.4f chips\n", max_ev_diff_vs_mw3);
  std::printf("  max |EV_mc14_sampled - EV_mc14_exact|= %.4f chips\n", max_ev_diff_sampled);
  std::printf("  mw3_storage=%s  mw3_arena=%.2f MiB  mw3_total=%.2f MiB  peak_rss=%.2f MiB\n",
              mw3_solver.compressed_16bit() ? "c16" : "f32", static_cast<double>(mw3_solver.arena_bytes()) / kMiB,
              static_cast<double>(mw3_solver.memory_bytes()) / kMiB,
              static_cast<double>(gs::platform::peak_rss_bytes()) / kMiB);
  std::printf("  timing: mw3_solve=%.3fs  mw3_eval=%.3fs  mc14_train=%.3fs  mc14_sample=%.3fs  mc14_exact_eval=%.3fs\n",
              mw3_solve_s, mw3_eval_s, mc14_train_s, mc14_sample_s, mc14_exact_eval_s);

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
    } else if (cmd == "compare-mc14") {
      return run_compare_mc14(argc - 2, argv + 2);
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
