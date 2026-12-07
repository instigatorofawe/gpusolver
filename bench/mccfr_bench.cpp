// ES-MCCFR throughput microbenchmark (docs/design/mc4.md §3; replaces preflop_scope.md §3.8's estimates).
//
//   mccfr_bench --game kuhn2|kuhn3|leduc|nlhe [nlhe: --profile v1|pushfold --seats N --stack BB
//               --postflop --buckets B --swa-preflop] [--threads N] [--mode hogwild|deterministic]
//               [--batch b] [--round T] [--epoch E] [--pass-every P] [--seconds S] [--warmup S] [--seed s]
//               [--describe] [--report N] [--iterations N]
//
// Runs whole rounds for --warmup seconds, then for --seconds, and reports the measured part: MCCFR
// iterations, traversals and node visits per second (a visit = a node entered by a traversal: decision,
// chance or terminal; decision visits = infoset touches), average-pass visits, ns per visit per thread, the
// table size, and the machine load. One line of key=value pairs (prefix RESULT) for scripts.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "gpusolver/build_info.hpp"
#include "gpusolver/mccfr/test_games.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_bench_nlhe.hpp"

using namespace gs::mccfr;
using Clock = std::chrono::steady_clock;

namespace {

struct Args {
  std::string game = "nlhe";
  bench::NlheBenchOptions nlhe;
  int threads = 0;
  Mode mode = Mode::kHogwild;
  uint32_t batch = 1024;
  uint64_t round = 16384;
  int64_t epoch = -1;  // -1: the contract default (T without flop roots, 64 T with)
  uint64_t pass_every = 16;
  double seconds = 10, warmup = 2;
  uint64_t seed = 1;
  bool describe = false;
  int report = 0;               // print the average strategy of the first N preflop decision nodes (nlhe)
  uint64_t iterations = 0;      // stop the measured part after this many MCCFR iterations (0: by --seconds)
};

double load_average() {
  double l[3] = {0, 0, 0};
  return getloadavg(l, 3) > 0 ? l[0] : -1;
}

template <class G>
int run(const G& game, const Args& a, const std::string& label, bool has_flop_roots) {
  gs::ThreadPoolOptions po;
  po.num_threads = a.threads;
  gs::ThreadPool pool(po);
  TrainerOptions o;
  o.mode = a.mode;
  o.seed = a.seed;
  o.batch = a.batch;
  o.iterations_per_round = a.round;
  o.epoch_iterations = a.epoch >= 0 ? uint64_t(a.epoch) : (has_flop_roots ? 64 * a.round : a.round);
  o.pass_every = a.pass_every;
  const auto t_build = Clock::now();
  Trainer<G> tr(game, o, pool);
  const double build_s = std::chrono::duration<double>(Clock::now() - t_build).count();
  const auto& l = tr.store().layout();
  std::printf("%s: threads %d, mode %s, T %llu, E %llu, P %llu; tables %.1f MB (%llu infosets, %llu infoset-actions)\n",
              label.c_str(), pool.num_threads(), mode_name(a.mode), (unsigned long long)o.iterations_per_round,
              (unsigned long long)o.epoch_iterations, (unsigned long long)o.pass_every, double(l.bytes) / 1e6,
              (unsigned long long)l.infosets, (unsigned long long)l.infoset_actions);
  std::printf("  SWA nodes whose average weight includes a third player's reach: %llu\n",
              (unsigned long long)tr.swa_multiparty_nodes());
  std::fflush(stdout);
  const double load_before = load_average();
  auto t0 = Clock::now();
  while (std::chrono::duration<double>(Clock::now() - t0).count() < a.warmup) tr.run_rounds(1);
  const TrainerStats s0 = tr.stats();
  const uint64_t it0 = tr.iteration();
  t0 = Clock::now();
  double el = 0;
  uint64_t rounds = 0;
  while (a.iterations ? tr.iteration() - it0 < a.iterations
                      : (el = std::chrono::duration<double>(Clock::now() - t0).count()) < a.seconds || rounds == 0) {
    tr.run_rounds(1);
    ++rounds;
  }
  el = std::chrono::duration<double>(Clock::now() - t0).count();
  const TrainerStats s1 = tr.stats();
  const double its = double(tr.iteration() - it0) / el;
  const double trav = double(s1.traversals - s0.traversals) / el;
  const double visits = double(s1.node_visits - s0.node_visits) / el;
  const double dec = double(s1.decision_visits - s0.decision_visits) / el;
  const double pass = double(s1.pass_visits - s0.pass_visits) / el;
  const double per_iter = double(s1.node_visits - s0.node_visits) / double(tr.iteration() - it0);
  const double load_after = load_average();
  std::printf("  %.3g iterations/s, %.3g traversals/s, %.3g visits/s (%.1f per iteration), %.3g decision visits/s,"
              " %.3g pass visits/s; %.1f ns per visit per thread; avg_pos_regret %.4g; load %.2f -> %.2f\n",
              its, trav, visits, per_iter, dec, pass, 1e9 * pool.num_threads() / (visits + pass),
              [&] {
                double m = 0;
                for (double x : tr.avg_pos_regret()) m += x;
                return m / game.num_players();
              }(),
              load_before, load_after);
  std::printf("RESULT game=%s threads=%d mode=%s round=%llu batch=%u pass_every=%llu seconds=%.2f build_s=%.2f "
              "table_mb=%.2f iterations_s=%.4g traversals_s=%.4g visits_s=%.4g visits_per_iteration=%.2f "
              "decision_visits_s=%.4g pass_visits_s=%.4g ns_per_visit_thread=%.2f load_before=%.2f load_after=%.2f\n",
              label.c_str(), pool.num_threads(), mode_name(a.mode), (unsigned long long)a.round, a.batch,
              (unsigned long long)a.pass_every, el, build_s, double(l.bytes) / 1e6, its, trav, visits, per_iter, dec,
              pass, 1e9 * pool.num_threads() / (visits + pass), load_before, load_after);
  if constexpr (std::is_same_v<G, bench::NlheBenchGame>) {
    // Range-weighted average strategy (combos out of 1326) at the first preflop decision nodes.
    int shown = 0;
    for (uint32_t i = 0; i < game.tree().size() && shown < a.report; ++i) {
      const PublicNode& n = game.tree().node(i);
      if (n.kind != NodeKind::kDecision || n.num_classes != 169) continue;
      double f[kMaxActions] = {};
      for (uint32_t c = 0; c < 169; ++c) {
        double sg[kMaxActions];
        tr.average_strategy(i, c, sg);
        for (uint32_t k = 0; k < n.num_children; ++k) f[k] += sg[k] * gs::hand_class_size(int(c)) / 1326.0;
      }
      std::printf("  node %u seat %d:", i, int(n.actor));
      for (uint32_t k = 0; k < n.num_children; ++k) std::printf(" %.2f%%", 100 * f[k]);
      std::printf("\n");
      ++shown;
    }
    std::printf("  MCCFR iterations %llu\n", (unsigned long long)tr.iteration());
  }
  return 0;
}

int usage() {
  std::fprintf(stderr,
               "usage: mccfr_bench --game kuhn2|kuhn3|leduc|nlhe [--profile v1|pushfold] [--seats N] [--stack BB]\n"
               "       [--postflop] [--buckets B] [--swa-preflop] [--threads N] [--mode hogwild|deterministic]\n"
               "       [--batch b] [--round T] [--epoch E] [--pass-every P] [--seconds S] [--warmup S] [--seed s]\n"
               "       [--describe] [--report N] [--iterations N]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument("missing value for " + k);
      return argv[++i];
    };
    try {
      if (k == "--game") a.game = next();
      else if (k == "--profile") a.nlhe.profile = next();
      else if (k == "--seats") a.nlhe.seats = std::stoi(next());
      else if (k == "--stack") a.nlhe.stack_bb = std::stoi(next());
      else if (k == "--postflop") a.nlhe.postflop = true;
      else if (k == "--buckets") a.nlhe.buckets = uint32_t(std::stoul(next()));
      else if (k == "--swa-preflop") a.nlhe.preflop_pass = false;
      else if (k == "--max-raises") a.nlhe.max_raises = std::stoi(next());
      else if (k == "--add-allin") a.nlhe.add_allin_threshold = std::stod(next());
      else if (k == "--threads") a.threads = std::stoi(next());
      else if (k == "--mode") {
        const std::string m = next();
        if (m != "hogwild" && m != "deterministic") return usage();
        a.mode = m == "deterministic" ? Mode::kDeterministic : Mode::kHogwild;
      } else if (k == "--batch") a.batch = uint32_t(std::stoul(next()));
      else if (k == "--round") a.round = std::stoull(next());
      else if (k == "--epoch") a.epoch = std::stoll(next());
      else if (k == "--pass-every") a.pass_every = std::stoull(next());
      else if (k == "--seconds") a.seconds = std::stod(next());
      else if (k == "--warmup") a.warmup = std::stod(next());
      else if (k == "--seed") a.seed = std::stoull(next());
      else if (k == "--describe") a.describe = true;
      else if (k == "--report") a.report = std::stoi(next());
      else if (k == "--iterations") a.iterations = std::stoull(next());
      else return usage();
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s\n", e.what());
      return usage();
    }
  }
  try {
    std::printf("%s\n", gs::build_info().c_str());
    if (a.game == "kuhn2" || a.game == "kuhn3") {
      KuhnGame g(a.game == "kuhn2" ? 2 : 3);
      return run(g, a, a.game, false);
    }
    if (a.game == "leduc") {
      LeducGame g;
      return run(g, a, a.game, false);
    }
    if (a.game != "nlhe") return usage();
    const auto t0 = Clock::now();
    bench::NlheBenchGame g(a.nlhe);
    const auto& s = g.summary();
    std::printf("nlhe %s %d seats %dbb%s: preflop %lld decisions / %lld actions, %lld flop roots; postflop %lld "
                "decisions (flop %lld, turn %lld, river %lld) / %lld actions, %lld templates; public tree %zu nodes;"
                " built in %.2f s\n",
                a.nlhe.profile.c_str(), a.nlhe.seats, a.nlhe.stack_bb,
                a.nlhe.postflop ? (" blueprint B=" + std::to_string(a.nlhe.buckets)).c_str() : " preflop-only",
                (long long)s.preflop_decisions, (long long)s.preflop_actions, (long long)s.flop_roots,
                (long long)s.postflop_decisions, (long long)s.postflop_by_street[0], (long long)s.postflop_by_street[1],
                (long long)s.postflop_by_street[2], (long long)s.postflop_actions,
                (long long)s.distinct_postflop_templates, g.tree().size(),
                std::chrono::duration<double>(Clock::now() - t0).count());
    {
      // Self-check of the stand-in terminals: zero-sum (no rake) on every terminal for a few deals.
      double worst = 0;
      for (uint64_t t = 0; t < 20; ++t) {
        RngStream rng(99, t, 0, RngPurpose::kValuePass);
        bench::NlheBenchGame::Deal d{};
        g.deal(rng, d);
        for (uint32_t i = 0; i < g.tree().size(); ++i) {
          if (g.tree().node(i).kind != NodeKind::kTerminal) continue;
          double sum = 0;
          for (int p = 0; p < a.nlhe.seats; ++p) sum += g.utility(i, p, d);
          worst = std::max(worst, std::fabs(sum));
        }
      }
      if (worst > 1e-9) throw std::logic_error("benchmark game is not zero-sum: " + std::to_string(worst));
    }
    if (a.describe) {
      for (const auto& line : g.describe_templates()) std::printf("  %s\n", line.c_str());
      return 0;
    }
    std::string label = "nlhe_" + a.nlhe.profile + "_" + std::to_string(a.nlhe.seats) + "max_" +
                        std::to_string(a.nlhe.stack_bb) + "bb" +
                        (a.nlhe.postflop ? "_B" + std::to_string(a.nlhe.buckets) : std::string("_preflop")) +
                        (a.nlhe.preflop_pass ? "" : "_swa");
    return run(g, a, label, s.flop_roots > 0);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
