// solve: run one of our solver backends on a spot until target exploitabilities are reached, with the same
// check rule and output contract as tools/pfs_baseline/poc_flop.rs (the PoC benchmark compares the two).
//
//   solve --board QsJh2d --pot 55 --stack 975 --flop-bet 33% --turn-bet 75% --turn-raise 3x \
//         --river-bet 75% --river-raise 3x --backend cpu
//   solve --ref tests/data/pfs_ref/S1.pfsref --backend ref --targets 0.5,0.1
//
// Spot (as bench/solve_ref.cpp):
//   --ref FILE              board, pot, stack, sizes, thresholds and ranges from a .pfsref header
//                           (combining it with any of the spot flags below is an error)
//   --board CARDS           3, 4 or 5 cards (sets the initial street)
//   --pot N --stack N       starting pot and effective stack (chips)
//   --{flop,turn,river}-{bet,raise} SIZES    both players (postflop-solver size syntax; "" = none)
//   --thresholds A,F,M      add-all-in, force-all-in, merging (default 1.5,0.15,0.1)
//   --oop-range R --ip-range R               default: the SRP ranges (tests/test_data.hpp)
//   --rake PCT[,CAP]        rake as % of the pot (gs.spot/2 game.rake.pct), capped at CAP chips (omitted = no
//                           cap) (docs/design/rake.md); also overrides a --ref file's rake. Default: none.
//                           With rake, exploitability is postflop-solver's raked definition and RESULT adds
//                           rake_pct= rake_cap= (ev_oop + ev_ip = pot minus the expected rake). CAP 0 means
//                           no rake (pfs rule; a warning is printed); an empty CAP is rejected
// Solver:
//   --backend cpu|hybrid|ref|resident   cpu (default) = CpuSolver (M4); hybrid = HybridSolver (M6, CPU +
//   GPU);
//                              ref = RefSolver (M3, single-threaded); resident (CUDA builds; prototype,
//                              docs/design/eng_gpu_resident.md) = the device-resident engine (whole arena in
//                              device memory, CUDA Graph replay of each iteration; turn and flop roots): when
//                              the spot is not supported or does not fit, prints "resident: fallback ..." and
//                              runs hybrid. Uses --gpu-threads, --gpu-lanes, --gpu-tg (persistent river
//                              blocks), --gpu-budget
//   --no-graph              resident: issue each iteration's launches directly instead of replaying a CUDA
//   Graph
//   --threads N             pool participants (default: all cores); ref always runs 1 thread; cpu / hybrid
//                           cap it at the spot's parallel width (1 for a river root): RESULT threads= is
//                           effective. hybrid: the CPU pool (GPU submission and completion need no thread)
//   --iso | --no-iso        suit isomorphism at chance nodes (default on)
//   --chunk N --ring N      scratch layout. ref: chunk / ring of its arena (default 1 / 1). cpu: accepted
//                           and ignored (river rows live in per-thread workspaces; docs/design/m4.md)
//   --batch-rows N --segments N   cpu / hybrid: river subtree batch size and river segments (0 = automatic)
//   --gpu-fraction F        hybrid: share of each turn's river boards solved on the GPU (default: Metal 0.35,
//                           CUDA 0.9)
//   --gpu-parts N --gpu-tg N --gpu-threads N --gpu-lanes N   hybrid: command buffers per traversal (Metal 4,
//                           CUDA 8), persistent threadgroups per command buffer (Metal 128, CUDA one wave of
//                           resident blocks), threads per threadgroup (256), terminal lanes (0 = the most
//                           that fit, 4 for SRP ranges)
//   --gpu-budget MIB        hybrid with CUDA: device memory the hybrid may use (gpu_memory_budget; lowers the
//                           fraction to fit). Default: the free device memory less a reserve
//   --cpu-eval              hybrid: best responses and values on the CPU after a shard sync (gpu_evaluation
//                           off; the behaviour before docs/design/eng_gpu_br.md). Default: on the device when
//                           it has evaluation kernels (CUDA); Metal always evaluates on the CPU
//   --compare-eval          hybrid with device evaluations: at every check also compute the best responses
//                           (and, raked, the values) on the CPU path, and the root values at the end; prints
//                           "  cmp ..." lines and adds eval_cmp_br / eval_cmp_expl / eval_cmp_ev (largest
//                           |device - cpu| / pot) to RESULT. Outside all timings
//   --qos interactive|initiated|utility   cpu / hybrid: QoS of the pool and the caller (default
//                           user-interactive)
//   --bits                  also print every check's exploitability as a hex float, and at the end a BITS
//   line:
//                           root values (hex floats), a current strategy and a hash of the arena's regrets
//                           and cumulative strategies (cpu / hybrid), to compare two builds bitwise
//   --pair-average          cpu / hybrid: update the average strategy every second iteration, two iterates at
//   once
//                           (CpuSolverOptions::pair_average)
//   --compact-average       cpu / hybrid: 16-bit average strategy without the last action
//   (CpuSolverOptions::compact_average)
//   --compact-river         cpu: river rows for each board's own hands (CpuSolverOptions::compact_river)
//   --half-regrets          cpu: 16-bit float regrets (CpuSolverOptions::half_regrets)
// Run:
//   --targets 1,0.5,0.3     exploitability targets, % of the starting pot (tokens kept verbatim in RESULT)
//   --max-iters N           default 5000
//   --average-start N       cpu / hybrid: do not store the average strategy before iteration index N (0 =
//   off; 1, 4,
//                           16, 64, ...: CpuSolverOptions::average_start). No checks until N + 1 iterations
//                           ran
//   --check-every N         default 10
//   --fine-ratio R          default 1.5
//   --check-rule predict|fine   when exploitability is computed (default predict). Both check every N
//                           iterations (multiples of N) and stop when every target is reached or at
//                           max-iters. Once the last value is <= R x the loosest target not reached yet
//                           ("fine zone"): fine (poc_flop.rs's rule, the one before
//                           docs/design/eng_gpu_br.md): after every iteration. predict
//                           (src/session/check_schedule.hpp): fits log(exploitability) against log(iteration)
//                           over the checks since DCFR's last average restart (iteration indices 1, 4, 16,
//                           64, 256, ...: the exploitability jumps there): the last 4, and those extended
//                           back until they span 20% of the iterations; in each one standard error off the
//                           slope, a prediction from the last check; the earlier one counts. Checks again
//                           after max(1, floor(S x the predicted iterations to that target)) iterations, at
//                           most N and at most up to iteration 4^k before the next restart; every iteration
//                           when no fit decreases, or 2 or fewer iterations are left
//   --predict-safety S      predict: the share of the predicted distance to skip (default 0.5; smaller = more
//                           checks, a smaller miss)
// Best-response time is measured separately and excluded from solve time; setup (tree, layout, arena,
// tables, thread pool) is build_s. Output: "  iter N  solve Xs  exploitability Y% pot" per check, then a
// summary, and as the last line "RESULT key=value ..." with flop backend threads iso iters solve_s
// ms_per_iter final_pct br_calls br_ms_per_call mem_bytes (arena) build_s check_every fine_ratio
// check_rule wall_s (solve + best responses),
// t_<tok> it_<tok> gap_<tok> w_<tok> per target token (-1 = not reached; gap = iterations since the previous
// check; w = wall time, solve plus best responses, when the target was seen),
// plus ev_oop ev_ip (root game values in chips under the final average strategies, poc_flop.rs's keys:
// sum to the starting pot; computed after the solve, outside solve_s), mem_total_bytes (arena + tables +
// workspaces + GPU buffers) and peak_rss_bytes; hybrid adds gpu_fraction (effective share of river boards
// on the GPU), gpu_busy (GPU busy time / solve time; busy = per traversal, the union of its command
// buffers' execution intervals), gpu_busy_river (GPU busy time / wall time of the river levels), cpu_idle
// (share of the CPU pool's time in the river levels not spent in tasks), gpu_wait (share of it spent
// waiting for the GPU) and gpu_start_lat_avg_ms / gpu_start_lat_max_ms (per traversal, first commit -> first
// GPU start). solve_s includes waiting for all GPU work (iterate() returns once it has
// completed); build_s is setup only (no iteration). Exit code 0 on success.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"  // GPUSOLVER_HAS_GPU_DEVICE
#include "gpusolver/solver_ref.hpp"
#include "gpusolver/thread_pool.hpp"
#include "session/check_schedule.hpp"
#if defined(GPUSOLVER_HAS_CUDA) && GPUSOLVER_HAS_CUDA
#include "cuda/resident_solver.hpp"
#endif

namespace {

constexpr const char* kSrpOop =
    "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
constexpr const char* kSrpIp = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[noreturn]] void usage(const char* msg) {
  std::fprintf(stderr, "solve: %s (see the comment at the top of bench/solve.cpp)\n", msg);
  std::exit(2);
}

long long peak_rss_bytes() { return (long long)gs::platform::peak_rss_bytes(); }  // bytes (macOS and Linux)

}  // namespace

int main(int argc, char** argv) {
  using namespace gs;
  std::string board_text, ref_path, backend = "cpu", targets_text = "1,0.5,0.3";
  bool pair_average = false;
  bool compact_average = false;
  bool compact_river = false;
  bool half_regrets = false;
  int pot = 0, stack = 0, threads = 0, average_start = 0, max_iters = 5000, check_every = 10, chunk = -1,
      ring = -1;
  int batch_rows = 0, segments = 0;
  [[maybe_unused]] int gpu_parts = 0, gpu_tg = 0, gpu_threads = 0, gpu_lanes = 0, gpu_budget_mib = 0;  // hybrid only
  std::string qos_name;  // empty: the backend's default
  double add = 1.5, force = 0.15, merge = 0.1, fine_ratio = 1.5, gpu_fraction = -1;
  bool iso = true, bits = false;
  [[maybe_unused]] bool cpu_eval = false, compare_eval = false;  // hybrid only
  [[maybe_unused]] bool no_graph = false;                         // resident only
  std::string check_rule = "predict";
  double predict_safety = 0.5;
  std::string bet[3], raise[3];
  bool have_size[3] = {};
  std::string range[2] = {kSrpOop, kSrpIp};
  std::string spot_flag;
  double rake_pct = 0, rake_cap = std::numeric_limits<double>::infinity();
  bool have_rake = false;
  auto parse_rake = [&](const std::string& v) {  // PCT[,CAP]
    const size_t comma = v.find(',');
    char* e = nullptr;
    const std::string pct_s = v.substr(0, comma);
    rake_pct = std::strtod(pct_s.c_str(), &e);
    if (pct_s.empty() || *e || !(rake_pct >= 0 && rake_pct <= 100)) usage("bad --rake percentage (0..100)");
    if (comma != std::string::npos) {
      const std::string cap_s = v.substr(comma + 1);  // empty would parse as 0 (= no rake): reject it
      rake_cap = std::strtod(cap_s.c_str(), &e);
      if (cap_s.empty() || *e || !(rake_cap >= 0)) usage("bad --rake cap (chips >= 0; omit ',CAP' for no cap)");
    }
    if (rake_pct > 0 && rake_cap == 0)
      std::fprintf(stderr, "warning: --rake cap 0 means no rake (postflop-solver rule); omit ',CAP' for no cap\n");
    have_rake = true;
  };

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) usage(("missing value for " + a).c_str());
      return argv[++i];
    };
    auto int_val = [&]() {
      const std::string v = val();
      char* end = nullptr;
      const long x = std::strtol(v.c_str(), &end, 10);
      if (v.empty() || *end) usage(("bad integer for " + a).c_str());
      return int(x);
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
    else if (a == "--pot") pot = int_val();
    else if (a == "--stack") stack = int_val();
    else if (a == "--backend") backend = val();
    else if (a == "--threads") threads = int_val();
    else if (a == "--iso") iso = true;
    else if (a == "--no-iso") iso = false;
    else if (a == "--bits")
      bits = true;
    else if (a == "--targets") targets_text = val();
    else if (a == "--max-iters") max_iters = int_val();
    else if (a == "--average-start")
      average_start = int_val();
    else if (a == "--pair-average")
      pair_average = true;
    else if (a == "--compact-average")
      compact_average = true;
    else if (a == "--compact-river")
      compact_river = true;
    else if (a == "--half-regrets")
      half_regrets = true;
    else if (a == "--check-every") check_every = int_val();
    else if (a == "--fine-ratio") fine_ratio = std::atof(val().c_str());
    else if (a == "--chunk") chunk = int_val();
    else if (a == "--ring") ring = int_val();
    else if (a == "--batch-rows") batch_rows = int_val();
    else if (a == "--segments") segments = int_val();
    else if (a == "--gpu-fraction") gpu_fraction = std::atof(val().c_str());
    else if (a == "--gpu-parts") gpu_parts = int_val();
    else if (a == "--gpu-tg") gpu_tg = int_val();
    else if (a == "--gpu-threads") gpu_threads = int_val();
    else if (a == "--gpu-lanes") gpu_lanes = int_val();
    else if (a == "--gpu-budget") gpu_budget_mib = int_val();
    else if (a == "--cpu-eval") cpu_eval = true;
    else if (a == "--no-graph") no_graph = true;
    else if (a == "--compare-eval") compare_eval = true;
    else if (a == "--check-rule") check_rule = val();
    else if (a == "--predict-safety") predict_safety = std::atof(val().c_str());
    else if (a == "--qos") qos_name = val();
    else if (a == "--rake") parse_rake(val());
    else if (a == "--oop-range") range[0] = val();
    else if (a == "--ip-range") range[1] = val();
    else if (a == "--thresholds") {
      if (std::sscanf(val().c_str(), "%lf,%lf,%lf", &add, &force, &merge) != 3) usage("bad --thresholds");
    } else usage(("unknown flag " + a).c_str());
  }

#if !(defined(GPUSOLVER_HAS_CUDA) && GPUSOLVER_HAS_CUDA)
  if (backend == "resident") {
    std::fprintf(stderr, "solve: --backend resident needs a CUDA build (GPUSOLVER_ENABLE_CUDA)\n");
    return 2;
  }
#endif
#if !GPUSOLVER_HAS_GPU_DEVICE
  if (backend == "hybrid") {
    std::fprintf(stderr, "solve: --backend hybrid needs a build with a GPU device (Metal, or GPUSOLVER_ENABLE_CUDA)\n");
    return 2;
  }
#endif
  if (backend != "cpu" && backend != "ref" && backend != "hybrid" && backend != "resident")
    usage(("unknown --backend " + backend + " (cpu, hybrid, ref, resident)").c_str());
  if (gpu_fraction > 1) usage("--gpu-fraction must be in [0, 1]");
  if (!qos_name.empty() && qos_name != "interactive" && qos_name != "initiated" && qos_name != "utility")
    usage("--qos must be interactive, initiated or utility");
  auto qos_or = [&](ThreadQos d) {
    return qos_name == "interactive" ? ThreadQos::kUserInteractive
           : qos_name == "initiated" ? ThreadQos::kUserInitiated
           : qos_name == "utility"   ? ThreadQos::kUtility
                                     : d;
  };
  if (!ref_path.empty() && !spot_flag.empty())
    usage(("--ref takes the whole spot from the file; drop " + spot_flag).c_str());
  if (max_iters < 1) usage("--max-iters must be >= 1");
  if (check_every < 1) check_every = 1;
  if (check_rule != "predict" && check_rule != "fine") usage("--check-rule must be predict or fine");
  if (!(predict_safety > 0 && predict_safety <= 1)) usage("--predict-safety must be in (0, 1]");
  if (cpu_eval && compare_eval) usage("--compare-eval needs device evaluations (drop --cpu-eval)");

  // Targets: (token as given, value), loosest first (poc_flop.rs).
  std::vector<std::pair<std::string, double>> targets;
  {
    size_t pos = 0;
    while (pos <= targets_text.size()) {
      const size_t end = std::min(targets_text.find(',', pos), targets_text.size());
      std::string tok = targets_text.substr(pos, end - pos);
      tok.erase(std::remove_if(tok.begin(), tok.end(), [](char c) { return c == ' '; }), tok.end());
      char* e = nullptr;
      const double v = std::strtod(tok.c_str(), &e);
      if (tok.empty() || *e || !(v > 0)) usage("bad --targets");
      targets.push_back({tok, v});
      pos = end + 1;
    }
    std::stable_sort(targets.begin(), targets.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
  }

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

    if (have_rake) {  // gs.spot/2 game.rake {pct, cap}: rate = pct / 100, no cap = infinity
      cfg.rake_rate = rake_pct / 100.0;
      cfg.rake_cap = rake_cap;
    }

    const double t_build = now();
    const ActionTree tree(cfg);
    std::array<PrivateHands, 2> hands;
    for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(range[p]), mask_of(board));
    std::unique_ptr<Solver> solver;
    std::string extra;
#if GPUSOLVER_HAS_GPU_DEVICE
    HybridSolver* hybrid = nullptr;
#endif
    if (backend == "ref") {
      RefSolverOptions o;
      o.use_isomorphism = iso;
      o.chunk_size = chunk >= 0 ? chunk : 1;
      o.scratch_ring = ring >= 0 ? ring : 1;
      solver = std::make_unique<RefSolver>(tree, board, hands, o);
    }
#if defined(GPUSOLVER_HAS_CUDA) && GPUSOLVER_HAS_CUDA
    if (backend == "resident") {
      cuda::ResidentSolverOptions o;
      o.use_isomorphism = iso;
      o.gpu_threads = gpu_threads;
      o.gpu_lanes = gpu_lanes;
      o.gpu_blocks = gpu_tg;
      o.gpu_memory_budget = size_t(gpu_budget_mib) << 20;
      o.cuda_graph = !no_graph;
      try {
        auto s = std::make_unique<cuda::ResidentSolver>(tree, board, hands, o);
        char buf[192];
        std::snprintf(buf, sizeof buf,
                      " gpu_device=\"%s\" gpu_lanes=%d gpu_blocks=%d gpu_buffers=%.3f GiB graph=%d launches_per_iter=%d",
                      s->gpu_device().c_str(), s->gpu_lanes(), s->gpu_blocks(),
                      double(s->gpu_buffer_bytes()) / double(1u << 30), int(s->cuda_graph()),
                      s->launches_per_iteration());
        extra = buf;
        solver = std::move(s);
      } catch (const std::exception& e) {
        std::printf("resident: fallback to hybrid (%s)\n", e.what());
        backend = "hybrid";
      }
    }
#endif
    if (solver) {
#if GPUSOLVER_HAS_GPU_DEVICE
    } else if (backend == "hybrid") {
      if (compact_river || half_regrets)
        throw std::invalid_argument("--compact-river, --half-regrets: cpu backend only");
      HybridSolverOptions o;
      o.compact_average = compact_average;
      o.use_isomorphism = iso;
      o.num_threads = threads;
      o.batch_rows = batch_rows;
      o.river_segments = segments;
      o.average_start = uint32_t(average_start);
      o.pair_average = pair_average;
      o.gpu_fraction = gpu_fraction;
      o.gpu_parts = gpu_parts;
      o.gpu_threadgroups = gpu_tg;
      o.gpu_threads = gpu_threads;
      o.gpu_lanes = gpu_lanes;
      o.gpu_memory_budget = size_t(gpu_budget_mib) << 20;
      o.gpu_evaluation = !cpu_eval;
      o.qos = qos_or(o.qos);
      set_current_thread_qos(o.qos);  // the caller is pool participant 0
      auto s = std::make_unique<HybridSolver>(tree, board, hands, o);
      char buf[192];
      std::snprintf(buf, sizeof buf,
                    " gpu=%d gpu_device=\"%s\" gpu_fraction=%.4f gpu_lanes=%d gpu_buffers=%.3f GiB gpu_eval=%d",
                    int(s->gpu_enabled()), s->gpu_device().c_str(), s->gpu_fraction(), s->gpu_lanes(),
                    double(s->gpu_buffer_bytes()) / double(1u << 30), int(s->gpu_evaluation()));
      extra = buf;
      hybrid = s.get();
      solver = std::move(s);
#endif
    } else {
      CpuSolverOptions o;
      o.compact_average = compact_average;
      o.compact_river = compact_river;
      o.half_regrets = half_regrets;
      o.use_isomorphism = iso;
      o.num_threads = threads;
      o.batch_rows = batch_rows;
      o.river_segments = segments;
      o.average_start = uint32_t(average_start);
      o.pair_average = pair_average;
      o.qos = qos_or(o.qos);
      set_current_thread_qos(o.qos);  // the caller is pool participant 0
      auto s = std::make_unique<CpuSolver>(tree, board, hands, o);
      extra = " river_batches=" + std::to_string(s->num_river_batches()) +
              " river_segments=" + std::to_string(s->river_segments()) +
              " river_tasks=" + std::to_string(s->num_river_tasks());
      solver = std::move(s);
    }
    const double build_s = now() - t_build;
    const TreeLayout& L = solver->layout();
    std::printf("board=%s pot=%d stack=%d hands oop=%d ip=%d | template nodes=%zu | turn boards=%d river boards=%d "
                "(unique %zu) | backend=%s threads=%d iso=%d | arena %.3f GiB, total %.3f GiB | build %.2fs%s\n",
                board_text.c_str(), cfg.starting_pot, cfg.effective_stack, solver->num_hands(0),
                solver->num_hands(1), tree.size(), L.num_boards(Street::kTurn), L.num_boards(Street::kRiver),
                L.unique_river_boards().size(), solver->backend(), solver->num_threads(), int(iso),
                double(solver->arena_bytes()) / double(1u << 30), double(solver->memory_bytes()) / double(1u << 30),
                build_s, extra.c_str());
    if (backend != "ref" && (chunk >= 0 || ring >= 0))
      std::printf("note: --chunk / --ring are ignored by the %s backend\n", backend.c_str());
    std::fflush(stdout);

    if (average_start < 0 || (average_start > 0 && max_iters <= average_start))
      usage("--average-start must be >= 0 and below --max-iters");
    if (average_start > 0 && backend != "cpu" && backend != "hybrid")
      usage("--average-start: cpu and hybrid only");
    const size_t nt = targets.size();
    std::vector<double> cross_s(nt, -1.0), cross_w(nt, -1.0);
    std::vector<long> cross_it(nt, -1), cross_gap(nt, -1);
    double solve_s = 0, br_s = 0, last_pct = std::nan("");
    int br_calls = 0, done = 0, last_check = 0;
    // --check-rule predict (src/session/check_schedule.hpp): the checks so far (iteration, exploitability) and
    // the iteration of the next check.
    std::vector<session::CheckSchedule::Check> trend;
    int next_check = check_every;
    auto loosest_open = [&] {
      for (size_t k = 0; k < nt; ++k)
        if (cross_s[k] < 0) return targets[k].second;
      return -1.0;
    };
    // Compare-eval maxima (|device - cpu path| / pot).
    [[maybe_unused]] double cmp_br = 0, cmp_expl = 0, cmp_ev = 0;
    [[maybe_unused]] int cmp_calls = 0;
    for (int t = 0; t < max_iters; ++t) {
      const double ts = now();
      solver->iterate(1);
      solve_s += now() - ts;
      done = t + 1;
      const double next = loosest_open();
      bool check = done == max_iters || done % check_every == 0;
      if (check_rule == "fine") {
        check = check || (next > 0 && last_pct <= fine_ratio * next);  // false while last_pct is NaN
      } else {
        check = check || done >= next_check;
      }
      if (check && done > average_start) {
        const double tb = now();
        last_pct = solver->exploitability_pct();
        br_s += now() - tb;
        ++br_calls;
        std::printf("  iter %5d  solve %8.3fs  exploitability %.4f%% pot\n", done, solve_s, last_pct);
        if (bits) std::printf("  bits %5d  exploitability %a\n", done, last_pct);
#if GPUSOLVER_HAS_GPU_DEVICE
        if (compare_eval && hybrid && hybrid->gpu_evaluation()) {  // outside the timings
          const double pot = cfg.starting_pot;
          const bool raked = cfg.raked();
          const auto bd = hybrid->best_response_values();
          const auto cd = raked ? hybrid->current_values() : std::array<double, 2>{};
          hybrid->set_gpu_evaluation(false);
          const auto bc = hybrid->best_response_values();
          const auto cc = raked ? hybrid->current_values() : std::array<double, 2>{};
          hybrid->set_gpu_evaluation(true);
          const double ed = 0.5 * ((bd[0] - cd[0]) + (bd[1] - cd[1])), ec = 0.5 * ((bc[0] - cc[0]) + (bc[1] - cc[1]));
          double dbr = 0;
          for (int p = 0; p < 2; ++p)
            dbr = std::max({dbr, std::fabs(bd[size_t(p)] - bc[size_t(p)]) / pot,
                            std::fabs(cd[size_t(p)] - cc[size_t(p)]) / pot});
          const double dex = std::fabs(ed - ec) / pot;
          cmp_br = std::max(cmp_br, dbr);
          cmp_expl = std::max(cmp_expl, dex);
          ++cmp_calls;
          std::printf("  cmp  %5d  device vs cpu path |diff| / pot: best response %.2e, exploitability %.2e "
                      "(%.7f%% vs %.7f%% pot)%s\n",
                      done, dbr, dex, 100 * ed / pot, 100 * ec / pot, ed == ec && bd == bc ? " bitwise" : "");
        }
#endif
        std::fflush(stdout);
        for (size_t k = 0; k < nt; ++k) {
          if (cross_s[k] < 0 && last_pct <= targets[k].second) {
            cross_s[k] = solve_s;
            cross_w[k] = solve_s + br_s;
            cross_it[k] = done;
            cross_gap[k] = done - last_check;
          }
        }
        last_check = done;
        if (std::all_of(cross_s.begin(), cross_s.end(), [](double s) { return s >= 0; })) break;
        // The next check (predict): the next multiple of check_every, sooner in the fine zone.
        trend.push_back({uint32_t(done), last_pct});
        next_check = (done / check_every + 1) * check_every;
        const double tg = loosest_open();
        if (tg > 0 && last_pct <= fine_ratio * tg)
          next_check = std::min(next_check, done + int(session::CheckSchedule::step(trend, uint32_t(done), tg,
                                                                                   predict_safety,
                                                                                   uint32_t(check_every))));
      }
    }

    std::printf("iterations=%d solve=%.3fs (%.2f ms/iter) | exploitability=%.4f%% pot | best response %d calls, "
                "%.1f ms/call | peak RSS %.3f GiB\n",
                done, solve_s, 1e3 * solve_s / std::max(done, 1), last_pct, br_calls,
                1e3 * br_s / std::max(br_calls, 1), double(peak_rss_bytes()) / double(1u << 30));
    // Root game values (pfs ev oop / ev ip), after the solve and outside the timings.
    const RootValues rv = solver->root_values();
#if GPUSOLVER_HAS_GPU_DEVICE
    if (compare_eval && hybrid && hybrid->gpu_evaluation()) {
      hybrid->set_gpu_evaluation(false);
      const RootValues rc = hybrid->root_values();
      hybrid->set_gpu_evaluation(true);
      for (int p = 0; p < 2; ++p) {
        cmp_ev = std::max(cmp_ev, std::fabs(rv.game_value[p] - rc.game_value[p]) / cfg.starting_pot);
        for (size_t i = 0; i < rv.ev[p].size(); ++i)
          cmp_ev = std::max(cmp_ev, std::fabs(double(rv.ev[p][i]) - double(rc.ev[p][i])) / cfg.starting_pot);
      }
      std::printf("compare-eval: %d checks, largest |device - cpu path| / pot: best response %.2e, exploitability "
                  "%.2e, root values (per hand) %.2e\n",
                  cmp_calls, cmp_br, cmp_expl, cmp_ev);
    }
#endif
    if (bits) {
      const Arena* ar = nullptr;
      if (auto* c = dynamic_cast<CpuSolver*>(solver.get())) ar = &c->arena();
#if GPUSOLVER_HAS_GPU_DEVICE
      if (auto* h = dynamic_cast<HybridSolver*>(solver.get())) ar = &h->arena();
#endif
#if defined(GPUSOLVER_HAS_CUDA) && GPUSOLVER_HAS_CUDA
      if (auto* r = dynamic_cast<cuda::ResidentSolver*>(solver.get())) ar = &r->arena();
#endif
      uint64_t hash = 1469598103934665603ull;  // FNV-1a over both regions
      if (ar)
        for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
          const auto* b = ar->at<unsigned char>(solver->layout().region_offset(k));
          for (size_t i = 0, n = solver->layout().region_bytes(k); i < n; ++i)
            hash = (hash ^ b[i]) * 1099511628211ull;
        }
      uint64_t sh = 0;  // a current strategy (the regrets) at the last decision instance
      const std::vector<NodeRef> inst = solver->decision_instances();
      if (!inst.empty()) {
        const NodeRef at = inst.back();
        std::vector<float> cs(size_t(solver->tree().node(at.node).num_children) * 1326);
        solver->current_strategy(at, cs.data());
        for (const float f : cs) {
          uint32_t u;
          std::memcpy(&u, &f, 4);
          sh = (sh ^ u) * 1099511628211ull;
        }
      }
      for (const auto& v : rv.ev)  // and the per-hand root values
        for (const float f : v) {
          uint32_t u;
          std::memcpy(&u, &f, 4);
          sh = (sh ^ u) * 1099511628211ull;
        }
      std::printf("BITS gv=%a,%a arena=%016llx current+ev=%016llx\n", rv.game_value[0], rv.game_value[1],
                  (unsigned long long)hash, (unsigned long long)sh);
    }
    std::string result;
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "RESULT flop=%s backend=%s threads=%d iso=%d iters=%d solve_s=%.4f ms_per_iter=%.3f final_pct=%.5f "
                  "br_calls=%d br_ms_per_call=%.3f mem_bytes=%zu build_s=%.3f check_every=%d fine_ratio=%g "
                  "check_rule=%s wall_s=%.4f",
                  board_text.c_str(), solver->backend(), solver->num_threads(), int(iso), done, solve_s,
                  1e3 * solve_s / std::max(done, 1), last_pct, br_calls, 1e3 * br_s / std::max(br_calls, 1),
                  solver->arena_bytes(), build_s, check_every, fine_ratio, check_rule.c_str(), solve_s + br_s);
    result = buf;
    for (size_t k = 0; k < nt; ++k) {
      const std::string& tok = targets[k].first;
      std::snprintf(buf, sizeof buf, " t_%s=%.4f it_%s=%ld gap_%s=%ld w_%s=%.4f", tok.c_str(), cross_s[k],
                    tok.c_str(), cross_it[k], tok.c_str(), cross_gap[k], tok.c_str(), cross_w[k]);
      result += buf;
    }
    std::snprintf(buf, sizeof buf, " ev_oop=%.6f ev_ip=%.6f mem_total_bytes=%zu peak_rss_bytes=%lld",
                  rv.game_value[0], rv.game_value[1], solver->memory_bytes(), peak_rss_bytes());
    result += buf;
    if (cfg.raked()) {
      std::snprintf(buf, sizeof buf, " rake_pct=%g rake_cap=%g", 100.0 * cfg.rake_rate, cfg.rake_cap);
      result += buf;
    }
#if GPUSOLVER_HAS_GPU_DEVICE
    if (hybrid) {
      const HybridStats st = hybrid->stats();
      const double pool_s = st.river_wall_s * st.participants;
      const double idle = pool_s > 0 ? 1.0 - (st.cpu_river_s + st.cpu_offload_s - st.cpu_wait_s) / pool_s : 0.0;
      const double wait = pool_s > 0 ? st.cpu_wait_s / pool_s : 0.0;
      std::printf("hybrid: gpu boards %lld of %lld per traversal | %lld traversals, %lld command buffers | river level "
                  "%.3f s wall, CPU river tasks %.3f s, GPU sums %.3f s (waiting %.3f s), pool idle %.1f%% | GPU busy "
                  "%.3f s (%.1f%% of solve, %.1f%% of the river level; exec sum over buffers %.3f s) | commit->GPU "
                  "start avg %.0f us, max %.0f us | submit %.1f us/traversal\n",
                  (long long)st.gpu_boards, (long long)st.total_boards, (long long)st.traversals,
                  (long long)st.command_buffers, st.river_wall_s, st.cpu_river_s, st.cpu_offload_s, st.cpu_wait_s,
                  100 * idle, st.gpu_busy_s, solve_s > 0 ? 100 * st.gpu_busy_s / solve_s : 0.0,
                  st.river_wall_s > 0 ? 100 * st.gpu_busy_s / st.river_wall_s : 0.0, st.gpu_exec_s,
                  st.traversals ? 1e6 * st.gpu_start_latency_sum_s / double(st.traversals) : 0.0,
                  1e6 * st.gpu_start_latency_max_s, st.traversals ? 1e6 * st.submit_s / double(st.traversals) : 0.0);
      std::snprintf(buf, sizeof buf,
                    " gpu_fraction=%.4f gpu_busy=%.4f gpu_busy_river=%.4f cpu_idle=%.4f gpu_wait=%.4f "
                    "gpu_start_lat_avg_ms=%.3f gpu_start_lat_max_ms=%.3f gpu_eval=%d",
                    hybrid->gpu_fraction(), solve_s > 0 ? st.gpu_busy_s / solve_s : 0.0,
                    st.river_wall_s > 0 ? st.gpu_busy_s / st.river_wall_s : 0.0, idle, wait,
                    st.traversals ? 1e3 * st.gpu_start_latency_sum_s / double(st.traversals) : 0.0,
                    1e3 * st.gpu_start_latency_max_s, int(hybrid->gpu_evaluation()));
      result += buf;
      if (compare_eval && hybrid->gpu_evaluation()) {
        std::snprintf(buf, sizeof buf, " eval_cmp_br=%.3e eval_cmp_expl=%.3e eval_cmp_ev=%.3e", cmp_br, cmp_expl, cmp_ev);
        result += buf;
      }
    }
#endif
    std::printf("%s\n", result.c_str());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "solve: %s\n", e.what());
    return 1;
  }
  return 0;
}
