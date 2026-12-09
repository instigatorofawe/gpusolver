// t0_ladder: the MC11b bucket ladder (docs/design/mc11b.md). Trains T0 (bucket-tied vector CFR over the exact
// engine, gpusolver/solver_tied.hpp) on a flop-root spot for each abstraction of a list, and reports the
// exploitability of the abstract strategy mapped back to the real game (each flop's exact best response,
// pfs's definition) against training time: the ladder's rungs, full width over the flops or with sampled flops.
//
//   t0_ladder --abs-dir ~/gpusolver/mc9/abs --abs <fp1>,<fp2>,exact --flops 16 --seconds 600
//   t0_ladder --abs <fp> --abs-dir DIR --flops 16 --flops-per-iter 4 --resident 4 --seconds 600
//   t0_ladder --abs rank,identity --board QsJh2h --max-iters 200
//
// The game: the first K canonical flops (bench/canonical_flops.hpp, as pcs_multiflop: a class's weight is its
// multiplicity times the flop's num_combinations, renormalized), or one flop given by --board, each followed by
// the spot of --ranges (a .pfsref header: ranges, pot, stack; default S3's) with a lean bet tree (flop bet 50%,
// turn and river bet 75%, no raises; --flop-bet / --turn-bet / --river-bet), no isomorphism.
//
// Rungs (--abs, comma-separated, run one after the other):
//   <fingerprint>  a gsabs abstraction (bare hex or sha256:hex) from --abs-dir (default: gsabs's cache dir);
//   <file>.gsabs   an abstraction file;
//                  its per-street buckets (flop / turn / river), shared by every board and flop of a street
//   rank           synthetic: the made-hand rank class (rank / 64) of hole + board, per street
//   identity       every (board, hand) its own bucket (one flop only): T0 is then the exact engine's DCFR
//   exact          no abstraction: the engine itself, full width on every flop (the ladder's reference)
// T0 options: --flops-per-iter M (0 = every flop every iteration, full width; M > 0: M flops drawn per
// iteration in proportion to their weights, with replacement, full width below each), --resident N (engines
// kept built; 0 = all), --seed S (draws).
// Common: --backend cpu|hybrid (the build's HybridSolver per flop; --gpu-fraction, --gpu-budget MIB per flop),
// --threads N, --seconds S (training time per rung; best responses excluded), --max-iters N, --check-factor F
// (checks at iteration counts F apart; default 1.25), --label, --dcfr A,B,G,R, --bb B (mbb unit, default 10).
// Output per check:
//   "csv,<label>,<rung>,<backend>,K<flops>,m<flops_per_iter>,<iter>,<flop_traversals>,<train_s>,<expl_pct>,
//    <expl_mbb>"
// and per rung "RESULT rung=... buckets=F/T/R table_bytes=... (T0's R and C) final_pct=... stats" with the
// phase times (build / expand / traverse / contract / apply), the evaluation's own engine builds under a
// resident cap (eval_builds / eval_build_s: not training) and peak_rss_bytes. flop_traversals counts
// flop-iterations (one per flop trained in an iteration, both players) for every rung, exact included.
// --threads sets the engines' threads and T0's apply pool (0: the hardware threads).
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "canonical_flops.hpp"
#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "gpusolver/solver_tied.hpp"

namespace {

using namespace gs;

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[noreturn]] void usage(const std::string& msg) {
  std::fprintf(stderr, "t0_ladder: %s (see the comment at the top of bench/t0_ladder.cpp)\n", msg.c_str());
  std::exit(2);
}

struct Args {
  std::string abs = "rank", abs_dir, backend = "cpu", label = "-", ranges, board;
  std::string flop_bet = "50%", turn_bet = "75%", river_bet = "75%";
  int flops = 1, pot = 0, stack = 0, threads = 0, flops_per_iter = 0, resident = 0;
  uint64_t seed = 1, max_iters = UINT64_MAX;
  double seconds = 60, check_factor = 1.25, bb = 10, gpu_fraction = -1, gpu_budget_mib = 0;
  DcfrParams dcfr;
};

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  for (std::string x; std::getline(ss, x, ',');)
    if (!x.empty()) out.push_back(x);
  return out;
}

// Made-hand rank classes (rank / 64), as tests/test_solver_tied.cpp.
constexpr uint32_t kRankBuckets = 1024;
void rank_buckets(Street, std::span<const Card> board, std::span<const Hole> hands, uint32_t* out) {
  for (size_t i = 0; i < hands.size(); ++i) {
    std::array<Card, 7> c{};
    c[0] = hands[i].c1;
    c[1] = hands[i].c2;
    bool blocked = false;
    for (size_t j = 0; j < board.size(); ++j) {
      c[2 + j] = board[j];
      blocked |= board[j] == hands[i].c1 || board[j] == hands[i].c2;
    }
    out[i] = blocked ? kNoTiedBucket : uint32_t(evaluate_hand(std::span<const Card>(c.data(), 2 + board.size())) >> 6);
  }
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) usage("missing value for " + k);
      return argv[++i];
    };
    if (k == "--abs") a.abs = val();
    else if (k == "--abs-dir") a.abs_dir = val();
    else if (k == "--backend") a.backend = val();
    else if (k == "--label") a.label = val();
    else if (k == "--ranges") a.ranges = val();
    else if (k == "--board") a.board = val();
    else if (k == "--flop-bet") a.flop_bet = val();
    else if (k == "--turn-bet") a.turn_bet = val();
    else if (k == "--river-bet") a.river_bet = val();
    else if (k == "--flops") a.flops = std::atoi(val().c_str());
    else if (k == "--pot") a.pot = std::atoi(val().c_str());
    else if (k == "--stack") a.stack = std::atoi(val().c_str());
    else if (k == "--threads") a.threads = std::atoi(val().c_str());
    else if (k == "--flops-per-iter") a.flops_per_iter = std::atoi(val().c_str());
    else if (k == "--resident") a.resident = std::atoi(val().c_str());
    else if (k == "--seed") a.seed = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--max-iters") a.max_iters = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--seconds") a.seconds = std::atof(val().c_str());
    else if (k == "--check-factor") a.check_factor = std::atof(val().c_str());
    else if (k == "--bb") a.bb = std::atof(val().c_str());
    else if (k == "--gpu-fraction") a.gpu_fraction = std::atof(val().c_str());
    else if (k == "--gpu-budget") a.gpu_budget_mib = std::atof(val().c_str());
    else if (k == "--dcfr") {
      double al = 0, be = 0, ga = 0;
      int r = 0;
      if (std::sscanf(val().c_str(), "%lf,%lf,%lf,%d", &al, &be, &ga, &r) != 4) usage("bad --dcfr");
      a.dcfr = {al, be, ga, r != 0};
    } else usage("unknown option " + k);
  }
  if (a.backend != "cpu" && a.backend != "hybrid") usage("--backend cpu|hybrid");
#if !GPUSOLVER_HAS_GPU_DEVICE
  if (a.backend == "hybrid") usage("--backend hybrid: this build has no GPU device");
#endif
  if (a.flops < 1 || a.flops > 1755) usage("--flops must be in [1, 1755]");
  if (!(a.check_factor > 1)) usage("--check-factor must be > 1");
  if (a.flops_per_iter < 0 || a.resident < 0) usage("--flops-per-iter and --resident must be >= 0");
  if (a.ranges.empty()) a.ranges = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/data/pfs_ref/S3.pfsref";

  try {
    const PfsRef ref = read_pfsref(a.ranges, /*with_nodes=*/false);
    TreeConfig cfg;
    cfg.initial_street = Street::kFlop;
    cfg.starting_pot = a.pot > 0 ? a.pot : ref.pot;
    cfg.effective_stack = a.stack > 0 ? a.stack : ref.stack;
    cfg.set_sizes(Street::kFlop, BetSizeOptions::parse(a.flop_bet, ""));
    cfg.set_sizes(Street::kTurn, BetSizeOptions::parse(a.turn_bet, ""));
    cfg.set_sizes(Street::kRiver, BetSizeOptions::parse(a.river_bet, ""));
    const double pot = cfg.starting_pot;
    const ActionTree tree(cfg);
    const Range r0 = Range::parse(ref.range[0]), r1 = Range::parse(ref.range[1]);

    // The flops and their weights.
    std::vector<std::vector<Card>> boards;
    std::vector<int> mult;
    if (!a.board.empty()) {
      const auto b = parse_cards(a.board);
      if (!b || b->size() != 3) usage("--board: three cards");
      boards.push_back(*b);
      mult.push_back(1);
    } else {
      const std::vector<bench::FlopClass> all = bench::canonical_flops();
      for (int f = 0; f < a.flops; ++f) {
        boards.emplace_back(all[size_t(f)].cards.begin(), all[size_t(f)].cards.end());
        mult.push_back(all[size_t(f)].multiplicity);
      }
    }
    const int K = int(boards.size());
    std::vector<std::array<PrivateHands, 2>> hands;
    for (const auto& b : boards) hands.push_back({private_hands(r0, mask_of(b)), private_hands(r1, mask_of(b))});

    auto make = [&](int f) -> std::unique_ptr<Solver> {
#if GPUSOLVER_HAS_GPU_DEVICE
      if (a.backend == "hybrid") {
        HybridSolverOptions h;
        h.use_isomorphism = false;
        h.num_threads = a.threads;
        h.dcfr = a.dcfr;
        h.gpu_fraction = a.gpu_fraction;
        h.gpu_memory_budget = size_t(a.gpu_budget_mib * double(1 << 20));
        return std::make_unique<HybridSolver>(tree, boards[size_t(f)], hands[size_t(f)], h);
      }
#endif
      CpuSolverOptions o;
      o.use_isomorphism = false;
      o.num_threads = a.threads;
      o.dcfr = a.dcfr;
      return std::make_unique<CpuSolver>(tree, boards[size_t(f)], hands[size_t(f)], o);
    };
    std::vector<double> weight(static_cast<size_t>(K));
    for (int f = 0; f < K; ++f) weight[size_t(f)] = double(mult[size_t(f)]) * make(f)->num_combinations();
    const double wsum = std::accumulate(weight.begin(), weight.end(), 0.0);
    for (double& w : weight) w /= wsum;

    std::printf("t0_ladder K %d backend %s lean tree flop %s turn %s river %s pot %d stack %d (%s), %s\n", K,
                a.backend.c_str(), a.flop_bet.c_str(), a.turn_bet.c_str(), a.river_bet.c_str(), cfg.starting_pot,
                cfg.effective_stack, ref.spot.c_str(),
                a.flops_per_iter ? ("flops sampled: " + std::to_string(a.flops_per_iter) + " per iteration").c_str()
                                 : "full width over the flops");
    for (int f = 0; f < std::min(K, 16); ++f)
      std::printf("  flop %d %s%s%s mult %d weight %.5f\n", f, card_string(boards[size_t(f)][0]).c_str(),
                  card_string(boards[size_t(f)][1]).c_str(), card_string(boards[size_t(f)][2]).c_str(),
                  mult[size_t(f)], weight[size_t(f)]);
    std::printf("csv,label,rung,backend,flops,m,iter,flop_traversals,train_s,expl_pct,expl_mbb\n");

    for (const std::string& rung : split(a.abs)) {
      const double t_build = now();
      std::string name = rung;
      std::optional<cardabs::Abstraction> abs;
      std::array<uint32_t, kNumStreets> nb{};
      TiedBucketFn fn;
      std::vector<TiedBuckets> ids;
      const bool exact = rung == "exact";
      if (rung == "rank") {
        nb = {kRankBuckets, kRankBuckets, kRankBuckets};
        fn = rank_buckets;
      } else if (rung == "identity") {
        if (K != 1) usage("--abs identity: one flop only (--flops 1 or --board)");
        CpuSolverOptions o;
        o.use_isomorphism = false;
        o.num_threads = 1;
        const CpuSolver probe(tree, boards[0], hands[0], o);
        ids.push_back(identity_tied_buckets(probe, nb));
      } else if (!exact) {
        const std::filesystem::path p(rung);
        abs = p.extension() == cardabs::kFileExtension
                  ? cardabs::Abstraction::read_file(p)
                  : cardabs::Abstraction::load(rung, std::filesystem::path(a.abs_dir));
        name = abs->fingerprint_hex().substr(0, 8);
        for (int si = 0; si < kNumStreets; ++si) nb[size_t(si)] = abs->num_buckets(cardabs::Street(si + 1));
        const cardabs::Abstraction* A = &*abs;
        fn = [A](Street, std::span<const Card> board, std::span<const Hole> hs, uint32_t* out) {
          std::array<uint16_t, kNumCombos> b{};
          A->board_buckets(board, b);
          for (size_t i = 0; i < hs.size(); ++i) {
            const uint16_t v = b[size_t(combo_index(hs[i]))];
            out[i] = v == cardabs::kNoBucket ? kNoTiedBucket : v;
          }
        };
      }

      double train = 0, last_pct = 0;
      uint64_t iters = 0, flop_trav = 0;
      auto check = [&](double expl_chips) {
        last_pct = 100.0 * expl_chips / pot;
        std::printf("csv,%s,%s,%s,K%d,m%d,%llu,%llu,%.6f,%.6g,%.6g\n", a.label.c_str(), name.c_str(), a.backend.c_str(),
                    K, exact ? 0 : a.flops_per_iter, (unsigned long long)iters, (unsigned long long)flop_trav, train,
                    last_pct, 1000.0 * expl_chips / a.bb);
        std::fflush(stdout);
      };
      auto done = [&] { return train >= a.seconds || iters >= a.max_iters; };
      uint64_t next = 1;
      auto advance = [&] {
        next = std::max(next + 1, uint64_t(std::ceil(double(next) * a.check_factor)));
      };
      if (exact) {
        std::vector<std::unique_ptr<Solver>> s;
        size_t bytes = 0;
        for (int f = 0; f < K; ++f) {
          s.push_back(make(f));
          bytes += s.back()->memory_bytes();
        }
        std::printf("rung exact: %d engines, %.1f MiB, build %.1f s\n", K, double(bytes) / double(1 << 20),
                    now() - t_build);
        auto expl = [&] {
          double e = 0;
          for (int f = 0; f < K; ++f) e += weight[size_t(f)] * s[size_t(f)]->exploitability();
          return e;
        };
        check(expl());
        while (!done()) {
          const uint64_t n = std::min(next, a.max_iters) - iters;
          const double t0 = now();
          for (auto& x : s) x->iterate(int(n));
          train += now() - t0;
          iters += n;
          flop_trav += n * uint64_t(K);
          check(expl());
          advance();
        }
        std::printf("RESULT rung=exact label=%s K=%d iters=%llu train_s=%.3f final_pct=%.6g engine_bytes=%zu "
                    "peak_rss_bytes=%llu\n",
                    a.label.c_str(), K, (unsigned long long)iters, train, last_pct, bytes,
                    (unsigned long long)platform::peak_rss_bytes());
        continue;
      }

      TiedOptions to;
      to.dcfr = a.dcfr;
      to.flops_per_iteration = a.flops_per_iter;
      to.seed = a.seed;
      to.resident = a.resident;
      to.num_threads = a.threads;
      std::unique_ptr<TiedTrainer> t =
          ids.empty() ? std::make_unique<TiedTrainer>(tree, weight, make, nb, fn, to)
                      : std::make_unique<TiedTrainer>(tree, weight, make, nb, std::move(ids), to);
      std::printf("rung %s: buckets %u / %u / %u, tables %.1f MiB (R and C, f64), memory %.1f MiB, build %.1f s\n",
                  name.c_str(), nb[0], nb[1], nb[2], double(t->tables().size) * 16 / double(1 << 20),
                  double(t->memory_bytes()) / double(1 << 20), now() - t_build);
      check(t->exploitability());
      while (!done()) {
        const uint64_t n = std::min(next, a.max_iters) - iters;
        const double t0 = now();
        t->iterate(int(n));
        train += now() - t0;
        iters += n;
        flop_trav = uint64_t(t->stats().flop_traversals);
        check(t->exploitability());
        advance();
      }
      const TiedStats& st = t->stats();
      std::printf(
          "RESULT rung=%s label=%s K=%d m=%d resident=%d buckets=%u/%u/%u iters=%llu flop_traversals=%lld "
          "train_s=%.3f final_pct=%.6g final_mbb=%.6g table_bytes=%zu memory_bytes=%zu builds=%lld build_s=%.3f "
          "expand_s=%.3f traverse_s=%.3f contract_s=%.3f apply_s=%.3f eval_builds=%lld eval_build_s=%.3f "
          "peak_rss_bytes=%llu\n",
          name.c_str(), a.label.c_str(), K, a.flops_per_iter, a.resident, nb[0], nb[1], nb[2],
          (unsigned long long)iters, (long long)st.flop_traversals, train, last_pct, last_pct * pot / 100 * 1000 / a.bb,
          size_t(t->tables().size) * 16, t->memory_bytes(), (long long)st.builds, st.build_s, st.expand_s,
          st.traverse_s, st.contract_s, st.apply_s, (long long)st.eval_builds, st.eval_build_s,
          (unsigned long long)platform::peak_rss_bytes());
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "t0_ladder: %s\n", e.what());
    return 1;
  }
  return 0;
}
