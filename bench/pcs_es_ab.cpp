// pcs_es_ab: the MC15a A/B harness (docs/design/mc15a.md). Trains one heads-up postflop spot with one method
// and prints exploitability (the exact engine's best response: % of the starting pot and mbb/hand) against
// training time, iterations and infoset touches, as CSV rows.
//
//   pcs_es_ab --ref tests/data/pfs_ref/S3.pfsref --method fw  --threads 16 --seconds 120
//   pcs_es_ab --ref ... --method pcs --turn-cards 8 --river-cards 8 --seed 1 --threads 16 --seconds 600
//   pcs_es_ab --ref ... --method es  --seed 1 --threads 16 --seconds 900
//
// Methods:
//   fw    full-width CpuSolver (the engine as it ships: DCFR, every chance outcome)
//   pcs   CpuSolver with public chance sampling (CpuSolverOptions::sampling): --turn-cards K, --river-cards K
//         (0 = all), --seed S
//   gfw   full-width HybridSolver (the build's GPU device: CUDA or Metal; the engine's defaults: gpu
//   fraction,
//         parts, device evaluations) (MC15b, docs/design/mc15b.md)
//   gpcs  HybridSolver with public chance sampling (HybridSolverOptions::sampling): --turn-cards,
//   --river-cards,
//         --seed as pcs; the drawn boards of the device's share run on the device
//         gfw / gpcs: --gpu-fraction F (default: the device's), --gpu-budget MIB (CUDA device memory; default
//         the free memory less a reserve); exploitability is the hybrid's own (CUDA: device best responses)
//   es    external-sampling MCCFR (MC4 core, gs_mccfr) on HuPostflopGame (gs_mccfr_hu): the same game, no
//         abstraction; --seed S, --round T (iterations per round, default 16384), --epoch E (linear weighting
//         by epoch discounting every E iterations, a multiple of T, default T). Every epoch sweeps the whole
//         table (about 0.17 s for S3's 4.2 GiB on the box): size E so the sweeps stay a small share of the
//         run (mc15a.md §3.4). --deterministic (batch-synchronous mode; default Hogwild)
// Common:
//   --ref FILE         spot from a .pfsref header (board, pot, stack, sizes, ranges)
//   --threads N        pool participants (CpuSolver caps it at the spot's parallel width; RESULT threads= is
//   the
//                      effective count). ES: worker threads. Exploitability is computed by a CpuSolver with
//                      N.
//   --seconds S        training-time budget (best responses excluded); --max-iters N; --target PCT (stop once
//                      the exploitability is at or below PCT % pot)
//   --dcfr A,B,G,R     fw / pcs: DCFR alpha, beta, gamma, reset at powers of 4 (0/1). Default 1.5,0,3,1 (pfs)
//   --batch-rows N     fw / pcs: river subtree batch rows (0 = 256)
//   --check-factor F   checks at geometrically spaced iteration counts (default 1.25; at least one iteration
//                      apart)
//   --bb CHIPS         big blind in chips for mbb/hand (default 10: the bench spots are 100bb deep)
//   --label TEXT       free text copied into every row
// Output: a header line, then per check "csv,<label>,<method>,<spot>,<threads>,<seed>,<iter>,<touches>,
// <train_s>,<expl_pct>,<expl_mbb>" (touches = infoset touches: (decision instance, hand) rows read or written
// by the traversals; ES: decision visits), and a last line "RESULT key=value ...". Memory: train_bytes = what
// training needs (fw / pcs: CpuSolver::memory_bytes; es: the MCCFR tables + public tree + the evaluation
// solver's arena is excluded) and peak_rss_bytes (everything, the evaluation solver included).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/mccfr/hu_postflop_game.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "gpusolver/thread_pool.hpp"

namespace {

using namespace gs;

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[noreturn]] void usage(const char* msg) {
  std::fprintf(stderr, "pcs_es_ab: %s (see the comment at the top of bench/pcs_es_ab.cpp)\n", msg);
  std::exit(2);
}

struct Args {
  std::string ref, method = "fw", label = "-";
  int threads = 0, turn_cards = 0, river_cards = 0, batch_rows = 0;
  uint64_t seed = 1, round = 16384, epoch = 0, max_iters = UINT64_MAX;
  bool deterministic = false;
  double seconds = 60, target = 0, check_factor = 1.25, bb = 10;
  double gpu_fraction = -1, gpu_budget_mib = 0;
  DcfrParams dcfr;
};

// Infoset touches per training iteration of a vector method: both traversals visit every decision instance on
// the boards they process (the traverser's rows are updated, the opponent's pushed), each with its actor's
// hands. Flop roots: k_t of the turn boards, k_r of each one's rivers.
double vector_touches(const Solver& s, int kt, int kr) {
  const ActionTree& t = s.tree();
  const TreeLayout& L = s.layout();
  const Street s0 = t.config().initial_street;
  std::array<double, kNumStreets> per{};  // sum of actor hand counts over decision templates, per street
  for (uint32_t n = 0; n < t.size(); ++n)
    if (t.node(n).kind == NodeKind::kDecision)
      per[street_index(t.node(n).street)] += s.num_hands(t.node(n).player);
  const double nt = s0 == Street::kFlop ? L.num_boards(Street::kTurn) : 1;
  const double nr = s0 == Street::kRiver ? 1 : 48;  // rivers per turn board without isomorphism
  const double dt = s0 == Street::kFlop ? (kt > 0 ? std::min<double>(kt, nt) : nt) : 1;
  const double dr = s0 == Street::kRiver ? 1 : (kr > 0 ? std::min<double>(kr, nr) : nr);
  double x = 0;
  if (s0 == Street::kFlop)
    x += per[0] + dt * per[1] + dt * dr * per[2];
  else if (s0 == Street::kTurn)
    x += per[1] + dr * per[2];
  else
    x += per[2];
  return 2 * x;
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) usage(("missing value for " + k).c_str());
      return argv[++i];
    };
    if (k == "--ref")
      a.ref = val();
    else if (k == "--method")
      a.method = val();
    else if (k == "--label")
      a.label = val();
    else if (k == "--threads")
      a.threads = std::atoi(val().c_str());
    else if (k == "--turn-cards")
      a.turn_cards = std::atoi(val().c_str());
    else if (k == "--river-cards")
      a.river_cards = std::atoi(val().c_str());
    else if (k == "--batch-rows")
      a.batch_rows = std::atoi(val().c_str());
    else if (k == "--seed")
      a.seed = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--round")
      a.round = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--epoch")
      a.epoch = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--max-iters")
      a.max_iters = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--deterministic")
      a.deterministic = true;
    else if (k == "--seconds")
      a.seconds = std::atof(val().c_str());
    else if (k == "--target")
      a.target = std::atof(val().c_str());
    else if (k == "--check-factor")
      a.check_factor = std::atof(val().c_str());
    else if (k == "--bb")
      a.bb = std::atof(val().c_str());
    else if (k == "--gpu-fraction")
      a.gpu_fraction = std::atof(val().c_str());
    else if (k == "--gpu-budget")
      a.gpu_budget_mib = std::atof(val().c_str());
    else if (k == "--dcfr") {
      double al, be, ga;
      int r;
      if (std::sscanf(val().c_str(), "%lf,%lf,%lf,%d", &al, &be, &ga, &r) != 4) usage("bad --dcfr");
      a.dcfr = {al, be, ga, r != 0};
    } else
      usage(("unknown option " + k).c_str());
  }
  if (a.ref.empty()) usage("--ref is required");
  if (a.method != "fw" && a.method != "pcs" && a.method != "es" && a.method != "gfw" && a.method != "gpcs")
    usage("--method fw|pcs|es|gfw|gpcs");
  const bool gpu = a.method == "gfw" || a.method == "gpcs";
  const bool sampled = a.method == "pcs" || a.method == "gpcs";
  if (gpu && !kHasGpuDevice) usage("gfw / gpcs need a build with a GPU device (Metal or CUDA)");
  if (!(a.check_factor > 1)) usage("--check-factor must be > 1");
  if (a.epoch == 0 && a.method == "es") a.epoch = a.round;

  try {
    const PfsRef ref = read_pfsref(a.ref, /*with_nodes=*/false);
    const TreeConfig cfg = ref.tree_config();
    const double pot = cfg.starting_pot;
    const double t_build = now();
    const ActionTree tree(cfg);
    std::array<PrivateHands, 2> hands;
    for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
    CpuSolverOptions o;
    o.use_isomorphism = false;
    o.num_threads = a.threads;
    o.batch_rows = a.batch_rows;
    o.dcfr = a.dcfr;
    if (sampled) {
      o.sampling.turn_cards = a.turn_cards;
      o.sampling.river_cards = a.river_cards;
      o.sampling.seed = a.seed;
      if (!o.sampling.enabled()) usage("pcs / gpcs need --turn-cards or --river-cards");
    }
    // fw / pcs / es: the CPU engine (es: for the export and the best response only); gfw / gpcs: the hybrid.
    std::unique_ptr<Solver> owned;
#if GPUSOLVER_HAS_GPU_DEVICE
    if (gpu) {
      HybridSolverOptions h;
      h.use_isomorphism = false;
      h.num_threads = a.threads;
      h.batch_rows = a.batch_rows;
      h.dcfr = a.dcfr;
      h.sampling = o.sampling;
      h.gpu_fraction = a.gpu_fraction;
      h.gpu_memory_budget = size_t(a.gpu_budget_mib * double(1 << 20));
      try {
        owned = std::make_unique<HybridSolver>(tree, ref.board, hands, h);
      } catch (const std::runtime_error& e) {
        // A CUDA build on a machine without a GPU (CI): ctest counts exit 77 as skipped (SKIP_RETURN_CODE).
        if (std::strstr(e.what(), "no CUDA device") == nullptr) throw;
        std::printf("pcs_es_ab: %s: skipped\n", e.what());
        return 77;
      }
    }
#endif
    if (!owned) owned = std::make_unique<CpuSolver>(tree, ref.board, hands, o);
    Solver& solver = *owned;
    std::printf("spot %s board %s pot %d stack %d hands %d/%d method %s threads(engine) %d\n",
                ref.spot.c_str(), ref.board_text.c_str(), cfg.starting_pot, cfg.effective_stack,
                solver.num_hands(0), solver.num_hands(1), a.method.c_str(), solver.num_threads());
    std::string gpu_info = "backend=cpu";
#if GPUSOLVER_HAS_GPU_DEVICE
    if (auto* hs = dynamic_cast<HybridSolver*>(&solver)) {
      char buf[256];
      std::snprintf(buf, sizeof buf, "backend=hybrid gpu_device=\"%s\" gpu_fraction=%.4f gpu_bytes=%zu",
                    hs->gpu_device().c_str(), hs->gpu_fraction(), hs->gpu_buffer_bytes());
      gpu_info = buf;
      std::printf("%s\n", gpu_info.c_str());
    }
#endif
    std::printf("csv,label,method,spot,threads,seed,iter,touches,train_s,expl_pct,expl_mbb\n");
    double train = 0, br_time = 0, touches = 0, last_pct = 0;
    uint64_t iters = 0;
    int checks = 0;
    int threads_eff = solver.num_threads();
    size_t train_bytes = solver.memory_bytes();
    auto check = [&](double expl_chips) {
      last_pct = 100.0 * expl_chips / pot;
      ++checks;
      std::printf("csv,%s,%s,%s,%d,%llu,%llu,%.6g,%.6f,%.6g,%.6g\n", a.label.c_str(), a.method.c_str(),
                  ref.spot.c_str(), threads_eff,
                  (unsigned long long)(sampled || a.method == "es" ? a.seed : 0), (unsigned long long)iters,
                  touches, train, last_pct, 1000.0 * expl_chips / a.bb);
      std::fflush(stdout);
    };
    auto done = [&] {
      return train >= a.seconds || iters >= a.max_iters ||
             (a.target > 0 && checks > 0 && last_pct <= a.target);
    };
    double build_s = 0;

    if (a.method != "es") {
      build_s = now() - t_build;
      const double per_iter = vector_touches(solver, sampled ? a.turn_cards : 0, sampled ? a.river_cards : 0);
      double next = 1;
      while (!done()) {
        const uint64_t want = std::max<uint64_t>(iters + 1, uint64_t(std::llround(next)));
        const uint64_t n = std::min(want, a.max_iters) - iters;
        const double t0 = now();
        solver.iterate(int(n));
        train += now() - t0;
        iters += n;
        touches += per_iter * double(n);
        next = std::max(next * a.check_factor, double(iters + 1));
        const double t1 = now();
        const double e = solver.exploitability();
        br_time += now() - t1;
        check(e);
      }
    } else {
      CpuSolver& cpu = static_cast<CpuSolver&>(solver);
      const mccfr::HuPostflopGame game(cpu);
      ThreadPoolOptions po;
      po.num_threads = a.threads > 0 ? a.threads : default_thread_count();
      ThreadPool pool(po);
      threads_eff = pool.num_threads();
      mccfr::TrainerOptions to;
      to.mode = a.deterministic ? mccfr::Mode::kDeterministic : mccfr::Mode::kHogwild;
      to.seed = a.seed;
      to.iterations_per_round = a.round;
      to.epoch_iterations = a.epoch;
      to.batch = uint32_t(std::min<uint64_t>(a.round, 1024));
      to.pass_every = 0;  // heads-up: SWA at every node is exact
      mccfr::Trainer<mccfr::HuPostflopGame> tr(game, to, pool);
      build_s = now() - t_build;
      train_bytes = tr.store().layout().bytes + game.tree().nodes.size() * sizeof(mccfr::PublicNode) +
                    game.tree().children.size() * sizeof(uint32_t);
      std::printf("es: %zu public nodes, %zu decision nodes, %llu infoset-actions, tables %.3f GiB\n",
                  game.tree().size(), game.decision_nodes().size(),
                  (unsigned long long)game.infoset_actions(),
                  double(tr.store().layout().bytes) / double(1u << 30));
      double next = 1;  // rounds
      uint64_t rounds = 0;
      while (!done()) {
        const uint64_t want = std::max<uint64_t>(rounds + 1, uint64_t(std::llround(next)));
        const uint64_t n = want - rounds;
        const double t0 = now();
        tr.run_rounds(n);
        train += now() - t0;
        rounds += n;
        iters = tr.iteration();
        touches = double(tr.stats().decision_visits);
        next = std::max(next * a.check_factor, double(rounds + 1));
        const double t1 = now();
        mccfr::export_average_strategy(game, tr, cpu);
        const double e = cpu.exploitability();
        br_time += now() - t1;
        check(e);
      }
    }
    std::printf(
        "RESULT spot=%s method=%s label=%s threads=%d seed=%llu turn_cards=%d river_cards=%d "
        "dcfr=%g,%g,%g,%d "
        "iters=%llu touches=%.6g train_s=%.3f br_s=%.3f build_s=%.3f final_pct=%.6g final_mbb=%.6g "
        "train_bytes=%zu peak_rss_bytes=%llu %s\n",
        ref.spot.c_str(), a.method.c_str(), a.label.c_str(), threads_eff, (unsigned long long)a.seed,
        a.turn_cards, a.river_cards, a.dcfr.alpha, a.dcfr.beta, a.dcfr.gamma,
        int(a.dcfr.reset_at_powers_of_4), (unsigned long long)iters, touches, train, br_time, build_s,
        last_pct, 10.0 * last_pct * pot / a.bb, train_bytes, (unsigned long long)platform::peak_rss_bytes(),
        gpu_info.c_str());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "pcs_es_ab: %s\n", e.what());
    return 1;
  }
  return 0;
}
