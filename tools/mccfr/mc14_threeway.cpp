// mc14_threeway: quality measures of nlhe_mccfr's abstracted three-way postflop (MC14; docs/design/mc14.md §7) on
// standalone three-seat spots (gs.spot/2 or gs.spotdoc/2, start.street flop / turn / river, three seats).
//
//   mc14_threeway exact --spot FILE [--rounds r1,r2,..] [--T n] [--seeds s1,s2,..] [--threads t]
//       A river spot with combo classes (exact information): ES-MCCFR to each report point (rounds of T
//       iterations), then mccfr::evaluate_exact: each seat's value, best-response value and gain (chips and %
//       of the starting pot), NashConv. With several seeds: the largest value difference between seeds.
//   mc14_threeway sampled --spot FILE --abstraction FP [--abs-dir D] [--rounds r1,..] [--T n] [--seeds s1,..]
//                         [--sample n] [--threads t]
//       A flop / turn / river spot over card buckets (FP "sha256:<hex>" of a gs.abs/1 file in --abs-dir or the
//       cache, or "synthetic:mod:F,T,R"): ES-MCCFR to each report point, then each seat's value and best
//       response on a fixed sample of n deals (SampledFlopGame: an upward-biased estimate of the abstraction's
//       best response; the bias shrinks with n). With several seeds: value differences and the L1 distance
//       between the seeds' root strategies, a plain mean over every class of the root (unweighted; classes the
//       spot never reaches count too, which dilutes it; mc14.md §7).
//   mc14_threeway size --spot FILE [--buckets F,T,R]
//       The N-seat tree: nodes, decisions and actions per street, store bytes at B buckets per street.
//   mc14_threeway blueprint-eval|blueprint --solution FILE --path P [--sample N] [--seed S]
//                                          [--exact] [--target PCT] [--max-iters N]
//                                          [--threads T] [--abstraction FILE] [--no-isomorphism]
//       Evaluates a saved blueprint's 3-way flop root via sampled best response (FlopGame / SampledFlopGame)
//       and optionally exact Mw3Solver lifting & comparison (Solution::evaluate_flop).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/flop_eval.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/store.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/bp3_eval.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/flop_game.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "spot/spot.hpp"

namespace nlhe = gs::mccfr::nlhe;

namespace {

struct Args {
  std::string cmd, spot, abstraction, abs_dir;
  std::string solution, path;
  std::vector<uint64_t> rounds{1, 4, 16, 64}, seeds{1};
  uint64_t T = 4096, sample = 100000, seed = 1;
  bool exact = false;
  bool no_iso = false;
  double target_pct = 0.5;
  uint32_t max_iters = 500;
  int threads = 4;
  std::array<uint32_t, 3> buckets{1000, 1000, 1000};
};

std::vector<uint64_t> list(const std::string& s) {
  std::vector<uint64_t> v;
  std::stringstream ss(s);
  std::string x;
  while (std::getline(ss, x, ',')) v.push_back(uint64_t(std::stod(x)));
  return v;
}

Args parse(int argc, char** argv) {
  if (argc < 2)
    throw std::invalid_argument(
        "usage: mc14_threeway exact|sampled|size|blueprint-eval|blueprint [--spot FILE | --solution FILE --path P] ...");
  Args a;
  a.cmd = argv[1];
  const bool bp_cmd = (a.cmd == "blueprint-eval" || a.cmd == "blueprint");
  if (bp_cmd) a.sample = 16384;
  for (int i = 2; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(k + " needs a value");
      return argv[++i];
    };
    if (k == "--spot") a.spot = val();
    else if (k == "--solution") a.solution = val();
    else if (k == "--path") a.path = val();
    else if (k == "--abstraction") a.abstraction = val();
    else if (k == "--abs-dir") a.abs_dir = val();
    else if (k == "--rounds") a.rounds = list(val());
    else if (k == "--seeds") a.seeds = list(val());
    else if (k == "--seed") a.seed = uint64_t(std::stod(val()));
    else if (k == "--T") a.T = uint64_t(std::stod(val()));
    else if (k == "--sample") a.sample = uint64_t(std::stod(val()));
    else if (k == "--exact") a.exact = true;
    else if (k == "--no-isomorphism") a.no_iso = true;
    else if (k == "--target") a.target_pct = std::stod(val());
    else if (k == "--max-iters") a.max_iters = uint32_t(std::stod(val()));
    else if (k == "--threads") a.threads = std::atoi(val().c_str());
    else if (k == "--buckets") {
      const auto b = list(val());
      if (b.size() != 3) throw std::invalid_argument("--buckets F,T,R");
      for (int s = 0; s < 3; ++s) a.buckets[size_t(s)] = uint32_t(b[size_t(s)]);
    } else {
      throw std::invalid_argument("unknown argument " + k);
    }
  }
  if (bp_cmd) {
    if (a.solution.empty()) throw std::invalid_argument("--solution FILE is required");
    if (a.path.empty()) throw std::invalid_argument("--path P is required");
  } else {
    if (a.spot.empty()) throw std::invalid_argument("--spot FILE is required");
  }
  return a;
}

std::string read_file(const std::string& p) {
  std::ifstream f(p);
  if (!f) throw std::runtime_error("cannot read " + p);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

gs::mccfr::TrainerOptions options(uint64_t seed, uint64_t T) {
  gs::mccfr::TrainerOptions o;
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = seed;
  o.iterations_per_round = T;
  o.batch = std::min<uint64_t>(T, 1024);
  o.epoch_iterations = T;
  o.pass_every = 0;
  return o;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

template <class G, class Eval>
void run(const Args& a, const nlhe::FlopGame& game, const Eval& eval_game) {
  gs::ThreadPoolOptions po;
  po.num_threads = a.threads;
  gs::ThreadPool pool(po);
  const double pot = double(game.spot().tree.starting_pot);
  std::vector<std::unique_ptr<gs::mccfr::Trainer<nlhe::FlopGame>>> trainers;
  for (uint64_t s : a.seeds) trainers.push_back(std::make_unique<gs::mccfr::Trainer<nlhe::FlopGame>>(game, options(s, a.T), pool));
  uint64_t done = 0;
  std::printf("%8s %6s %10s %10s  %-28s %-28s\n", "rounds", "seed", "NashConv", "%pot", "gain per seat (chips)",
              "value per seat (chips)");
  for (uint64_t r : a.rounds) {
    std::vector<std::vector<double>> values;
    std::vector<std::vector<double>> root_rows;
    for (size_t k = 0; k < trainers.size(); ++k) {
      auto& tr = *trainers[k];
      const auto t0 = std::chrono::steady_clock::now();
      if (r > done) tr.run_rounds(r - done);
      const double train_s = seconds_since(t0);
      auto pol = [&](uint32_t node, uint32_t cls, double* out) { tr.average_strategy(node, cls, out); };
      const auto t1 = std::chrono::steady_clock::now();
      const gs::mccfr::ExactResult ex = gs::mccfr::evaluate_exact(eval_game, pol);
      std::printf("%8llu %6llu %10.2f %9.3f%%  %8.2f %8.2f %8.2f    %9.2f %9.2f %9.2f   (train %.1fs, eval %.1fs)\n",
                  (unsigned long long)r, (unsigned long long)a.seeds[k], ex.nash_conv, 100 * ex.nash_conv / pot,
                  ex.best_response[0] - ex.value[0], ex.best_response[1] - ex.value[1],
                  ex.best_response[2] - ex.value[2], ex.value[0], ex.value[1], ex.value[2], train_s,
                  seconds_since(t1));
      values.push_back(ex.value);
      // The root decision's average strategy per class (for the seed comparison).
      const auto& root = game.tree().nodes[0];
      std::vector<double> rows(size_t(root.num_classes) * root.num_children);
      for (uint32_t c = 0; c < root.num_classes; ++c) tr.average_strategy(0, c, rows.data() + size_t(c) * root.num_children);
      root_rows.push_back(std::move(rows));
    }
    std::fflush(stdout);
    if (trainers.size() > 1) {
      double dv = 0, l1 = 0;
      for (size_t k = 1; k < values.size(); ++k)
        for (int p = 0; p < 3; ++p) dv = std::max(dv, std::abs(values[k][size_t(p)] - values[0][size_t(p)]));
      const auto& root = game.tree().nodes[0];
      for (size_t k = 1; k < root_rows.size(); ++k) {
        double s = 0;
        for (size_t i = 0; i < root_rows[0].size(); ++i) s += std::abs(root_rows[k][i] - root_rows[0][i]);
        l1 = std::max(l1, s / double(root.num_classes));
      }
      std::printf("%8llu  seeds: max value difference %.2f chips (%.3f%% pot); root strategy L1 per class %.4f\n",
                  (unsigned long long)r, dv, 100 * dv / pot, l1);
    }
    done = r;
  }
}

int size_cmd(const Args& a, const gs::spot::MultiwaySpot& ms) {
  const gs::spot::MultiwayTree t(ms.tree);
  const auto d = t.decisions(), ac = t.actions();
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const auto& n = t.node(i);
    if (n.kind == gs::NodeKind::kDecision)
      bytes += uint64_t(a.buckets[size_t(street_index(n.street))]) * gs::mccfr::infoset_stride(n.num_children);
  }
  std::printf("nodes %zu (chance %d, fold %d, showdown %d); decisions %lld / %lld / %lld; actions %lld / %lld / %lld\n",
              t.size(), t.count(gs::NodeKind::kChance), t.count(gs::NodeKind::kFold), t.count(gs::NodeKind::kShowdown),
              (long long)d[0], (long long)d[1], (long long)d[2], (long long)ac[0], (long long)ac[1], (long long)ac[2]);
  std::printf("store at %u / %u / %u buckets: %.2f MB\n", a.buckets[0], a.buckets[1], a.buckets[2], double(bytes) / 1e6);
  return 0;
}

int blueprint_eval_cmd(const Args& a) {
  using nlohmann::json;
  gs::api::Status st;
  auto backend = gs::mccfr_engine::open_preflop_solution(a.solution, st, a.abstraction);
  if (!backend) {
    throw std::runtime_error(a.solution + ": " + st.message);
  }
  gs::api::ProjectQuery pq;
  pq.path = a.path;
  const gs::api::Projection proj = backend->project(pq);
  if (!proj.status.ok()) {
    throw std::runtime_error("project " + a.path + ": " + proj.status.message);
  }
  if (proj.seats.size() != 3) {
    throw std::invalid_argument("expected a 3-way flop root (got " + std::to_string(proj.seats.size()) + " live seats)");
  }
  const auto pol = backend->abstract_policy(proj.root_path, st);
  if (!pol) {
    throw std::runtime_error("abstract_policy " + proj.root_path + ": " + st.message);
  }

  std::printf("blueprint 3-way root %s  pot %lld  min_stack %lld  seats %s (%.1f) / %s (%.1f) / %s (%.1f) combos\n",
              proj.root_path.c_str(), (long long)proj.pot, (long long)proj.stack, proj.seat_ids[0].c_str(),
              proj.combos[0], proj.seat_ids[1].c_str(), proj.combos[1], proj.seat_ids[2].c_str(), proj.combos[2]);

  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(proj.spot_json);
  const nlhe::SampledEval3Result sr = nlhe::evaluate_sampled_flop3(ms, *pol, {a.sample, a.seed});
  std::printf("sampled (%llu deals, seed %llu, %.2fs): NashConv %.2f chips (%.3f%% pot), mean gain %.3f%% pot\n",
              (unsigned long long)sr.deals, (unsigned long long)sr.seed, sr.seconds, sr.nash_conv, sr.nash_conv_pct,
              sr.mean_gain_pct);
  std::printf("  EV    (%s / %s / %s): %8.2f / %8.2f / %8.2f chips\n", proj.seat_ids[0].c_str(),
              proj.seat_ids[1].c_str(), proj.seat_ids[2].c_str(), sr.value[0], sr.value[1], sr.value[2]);
  std::printf("  gain  (%s / %s / %s): %8.2f / %8.2f / %8.2f chips (%.3f%% / %.3f%% / %.3f%% pot)\n",
              proj.seat_ids[0].c_str(), proj.seat_ids[1].c_str(), proj.seat_ids[2].c_str(), sr.gain[0], sr.gain[1],
              sr.gain[2], sr.gain_pct[0], sr.gain_pct[1], sr.gain_pct[2]);

  if (a.exact) {
    gs::api::FlopEvalQuery eq;
    eq.path = proj.root_path;
    eq.target_pct = a.target_pct;
    eq.max_iterations = a.max_iters;
    eq.threads = a.threads;
    eq.isomorphism = !a.no_iso;
    eq.t2_sizes = "";
    const gs::api::FlopEval fe = gs::api::detail::evaluate_flop_mw3(proj, *pol, eq, &sr);
    if (!fe.status.ok()) throw std::runtime_error("evaluate_flop_mw3: " + fe.status.message);
    const json r = json::parse(fe.report_json);
    if (r["exact"].is_null()) {
      std::printf("exact skipped: %s\n", r.value("exact_skipped_reason", std::string("out of memory")).c_str());
    } else {
      const auto& ex = r["exact"];
      const auto& t1 = r["t1"];
      std::printf("exact (%lld iters, %.2fs, %s): mean gain %.4f%% pot, NashConv %.4f%% pot; EV %.2f / %.2f / %.2f\n",
                  ex["iterations"].get<long long>(), ex["solve_s"].get<double>(),
                  r["projection"].value("compressed_16bit", false) ? "c16" : "f32",
                  ex["exploitability_pct"].get<double>(), ex["nash_conv_pct"].get<double>(),
                  ex["value"][0].get<double>(), ex["value"][1].get<double>(), ex["value"][2].get<double>());
      std::printf("T1 lifted blueprint (%.2fs): mean gain %.4f%% pot, NashConv %.4f%% pot; gains %.4f%% / %.4f%% / "
                  "%.4f%% pot\n",
                  t1["seconds"].get<double>(), t1["exploitability_pct"].get<double>(),
                  t1["nash_conv_pct"].get<double>(), t1["gain_pct"][0].get<double>(), t1["gain_pct"][1].get<double>(),
                  t1["gain_pct"][2].get<double>());
      std::printf("  lifted EV: %.2f / %.2f / %.2f; L1 all %.4f (flop %.4f, turn %.4f, river %.4f)\n",
                  t1["value"][0].get<double>(), t1["value"][1].get<double>(), t1["value"][2].get<double>(),
                  t1["l1"].value("all", 0.0), t1["l1"].value("flop", 0.0), t1["l1"].value("turn", 0.0),
                  t1["l1"].value("river", 0.0));
      for (const auto& seat : r["t3"]["seats"]) {
        std::printf("  T3 %-6s mean_diff %+.4f bb, mean_|diff| %.4f bb, max_|diff| %.4f bb (%s)\n",
                    seat["seat"].get<std::string>().c_str(), seat["mean_diff_bb"].get<double>(),
                    seat["mean_abs_diff_bb"].get<double>(), seat["max_abs_diff_bb"].get<double>(),
                    seat["max_class"].get<std::string>().c_str());
      }
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.cmd == "blueprint-eval" || a.cmd == "blueprint") return blueprint_eval_cmd(a);
    const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(read_file(a.spot));
    if (a.cmd == "size") return size_cmd(a, ms);
    if (a.cmd == "exact") {
      const nlhe::FlopGame g(ms, nullptr, nlhe::FlopGame::Classes::kCombos);
      std::printf("exact: river spot, %zu public nodes, combo classes\n", g.tree().size());
      run<nlhe::FlopGame>(a, g, g);
      return 0;
    }
    if (a.cmd == "sampled") {
      if (a.abstraction.empty()) throw std::invalid_argument("--abstraction FP is required");
      auto bk = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(a.abstraction, "", a.abs_dir));
      const nlhe::FlopGame g(ms, bk);
      const nlhe::SampledFlopGame sample(g, a.sample, 0x5eed);
      std::printf("sampled: %zu public nodes, buckets %u / %u / %u, %llu sampled deals\n", g.tree().size(),
                  bk->buckets(0), bk->buckets(1), bk->buckets(2), (unsigned long long)a.sample);
      run<nlhe::FlopGame>(a, g, sample);
      return 0;
    }
    throw std::invalid_argument("unknown command " + a.cmd);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc14_threeway: %s\n", e.what());
    return 1;
  }
}
