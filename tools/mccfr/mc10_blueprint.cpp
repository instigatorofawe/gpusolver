// mc10_blueprint: sizes and training measurements of nlhe_mccfr blueprints with an abstracted heads-up postflop
// (MC10; docs/design/mc10.md §5).
//
//   mc10_blueprint size --spot FILE [--buckets F,T,R]
//       The blueprint of a preflop-rooted spot (a gs.spot/2 or a gs.spotdoc/2 file with tree.postflop
//       entries): flop roots with postflop, shared templates, postflop nodes and decisions and actions per
//       street, infosets and infoset-actions (preflop 169 classes, postflop B buckets per street), and the
//       store bytes (mccfr::StoreLayout: 12 B per infoset-action plus alignment).
//   mc10_blueprint train --spot FILE --abstraction FP [--abs-dir D] [--threads t] [--T n] [--batch b]
//                        [--mode hogwild|deterministic] [--seed s] [--report r1,r2,..] [--epoch-rounds e]
//                        [--pruning] [--prune-start-round r] [--prune-c c] [--deals n]
//       Trains to each report point (rounds of T MCCFR iterations) and prints the elapsed time, MCCFR
//       iterations per second (each iteration traverses once per seat), the average positive regret (mccfr.md
//       §7: mbb/hand, preflop and per postflop street), the pruned share of prunable actions, the sampled
//       root EVs (--deals, mbb/hand with standard errors) and the peak RSS. FP is "sha256:<hex>" (a gs.abs/1
//       file in --abs-dir or the cache) or "synthetic:mod:F,T,R".
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/mccfr/store.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "spot/spot.hpp"

namespace nlhe = gs::mccfr::nlhe;
namespace rules = gs::mccfr::rules;
using nlohmann::json;

namespace {

struct Args {
  std::string cmd, spot, abstraction, abs_dir, mode = "hogwild";
  std::array<uint32_t, 3> buckets{1000, 1000, 1000};
  int threads = 0;
  uint64_t T = 16384, seed = 1, epoch_rounds = 64, prune_start = 0;
  uint32_t batch = 1024;
  bool pruning = false;
  double prune_c = 1000;
  int64_t deals = 1 << 16;
  std::vector<uint64_t> report{1, 10};
};

std::vector<uint64_t> list_u64(const std::string& s) {
  std::vector<uint64_t> v;
  std::stringstream ss(s);
  std::string x;
  while (std::getline(ss, x, ',')) v.push_back(std::stoull(x));
  return v;
}

Args parse(int argc, char** argv) {
  if (argc < 2) throw std::invalid_argument("usage: mc10_blueprint size|train --spot FILE ...");
  Args a;
  a.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(k + " needs a value");
      return argv[++i];
    };
    if (k == "--spot") a.spot = val();
    else if (k == "--abstraction") a.abstraction = val();
    else if (k == "--abs-dir") a.abs_dir = val();
    else if (k == "--buckets") {
      const auto v = list_u64(val());
      if (v.size() != 3) throw std::invalid_argument("--buckets F,T,R");
      a.buckets = {uint32_t(v[0]), uint32_t(v[1]), uint32_t(v[2])};
    } else if (k == "--threads") a.threads = std::stoi(val());
    else if (k == "--T") a.T = std::stoull(val());
    else if (k == "--batch") a.batch = uint32_t(std::stoul(val()));
    else if (k == "--mode") a.mode = val();
    else if (k == "--seed") a.seed = std::stoull(val());
    else if (k == "--report") a.report = list_u64(val());
    else if (k == "--epoch-rounds") a.epoch_rounds = std::stoull(val());
    else if (k == "--pruning") a.pruning = true;
    else if (k == "--prune-start-round") a.prune_start = std::stoull(val());
    else if (k == "--prune-c") a.prune_c = std::stod(val());
    else if (k == "--deals") a.deals = std::stoll(val());
    else throw std::invalid_argument("unknown option " + k);
  }
  if (a.spot.empty()) throw std::invalid_argument("--spot FILE is required");
  return a;
}

std::string read_spot(const std::string& file) {
  std::ifstream f(file);
  if (!f) throw std::runtime_error("cannot read " + file);
  std::stringstream ss;
  ss << f.rdbuf();
  json j = json::parse(ss.str());
  if (j.value("schema", "") == "gs.spotdoc/2") j = j["spot"];
  return j.dump();
}

struct Loaded {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::shared_ptr<const nlhe::Blueprint> bp;
  nlhe::GameSettings settings;
};
Loaded load(const std::string& file) {
  Loaded l;
  const gs::spot::CheckResult r = gs::spot::check_preflop(read_spot(file));
  if (const auto* e = r.first_error()) throw std::runtime_error(file + ": " + e->pointer + ": " + e->message);
  l.normalized = r.normalized_json;
  rules::CompileResult cr = rules::compile_json(l.normalized);
  if (!cr.ok) throw std::runtime_error("the preflop tree does not compile");
  l.tree = std::make_unique<rules::PreflopTree>(std::move(cr.tree));
  l.bp = std::make_shared<const nlhe::Blueprint>(*l.tree, l.normalized);
  const json n = json::parse(l.normalized);
  const json& rk = n["game"]["rake"];
  l.settings.rake.rate = rk.value("pct", 0.0) / 100.0;
  l.settings.rake.cap = rk.contains("cap") ? rk["cap"].get<double>() : std::numeric_limits<double>::infinity();
  l.settings.rake.no_flop_no_drop = rk.value("no_flop_no_drop", true);
  for (const json& s : n["seats"])
    if (s.contains("range")) throw std::runtime_error("mc10_blueprint: full ranges only");
  return l;
}

double peak_rss_mb() {
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
  return double(ru.ru_maxrss) / 1e6;
#else
  return double(ru.ru_maxrss) / 1e3;
#endif
}

int cmd_size(const Args& a) {
  const Loaded l = load(a.spot);
  const nlhe::Blueprint& bp = *l.bp;
  const auto& c = bp.counts();
  const auto& pc = l.tree->counts();
  std::printf("spot %s: %d seats\n", a.spot.c_str(), l.tree->seats());
  std::printf("preflop: %lld nodes, %lld decisions, %lld actions, %lld flop roots\n", (long long)l.tree->size(),
              (long long)pc.decisions, (long long)pc.actions, (long long)pc.flop_roots);
  std::printf("postflop: %lld roots, %lld templates, %lld nodes (%lld chance, %lld terminal)\n", (long long)c.roots,
              (long long)c.templates, (long long)c.nodes, (long long)c.chance, (long long)c.terminals);
  if (c.multiway_roots > 0)  // MC14
    std::printf("  three-way: %lld roots, %lld nodes\n", (long long)c.multiway_roots, (long long)c.multiway_nodes);
  const char* names[3] = {"flop", "turn", "river"};
  int64_t dec = 0, act = 0, inf = 169 * pc.decisions, ia = 169 * pc.actions;
  for (int s = 0; s < 3; ++s) {
    std::printf("  %-5s decisions %9lld  actions %9lld  B %5u  infosets %12lld  infoset-actions %13lld\n", names[s],
                (long long)c.decisions[size_t(s)], (long long)c.actions[size_t(s)], a.buckets[size_t(s)],
                (long long)(c.decisions[size_t(s)] * a.buckets[size_t(s)]),
                (long long)(c.actions[size_t(s)] * a.buckets[size_t(s)]));
    dec += c.decisions[size_t(s)];
    act += c.actions[size_t(s)];
    inf += c.decisions[size_t(s)] * a.buckets[size_t(s)];
    ia += c.actions[size_t(s)] * a.buckets[size_t(s)];
  }
  // The store as the trainer lays it out (the game's public tree with synthetic buckets of the same counts).
  nlhe::GameSettings s = l.settings;
  s.blueprint = l.bp;
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic(a.buckets));
  const nlhe::PreflopGame g(*l.tree, s);
  const gs::mccfr::StoreLayout lay = gs::mccfr::StoreLayout::of(g.tree());
  std::printf("postflop decisions %lld, actions %lld\n", (long long)dec, (long long)act);
  std::printf("total: public nodes %zu, infosets %lld, infoset-actions %lld (layout %llu / %llu), store %.3f GB\n",
              g.tree().size(), (long long)inf, (long long)ia, (unsigned long long)lay.infosets,
              (unsigned long long)lay.infoset_actions, double(lay.bytes) / 1e9);
  return 0;
}

int cmd_train(const Args& a) {
  const Loaded l = load(a.spot);
  if (a.abstraction.empty()) throw std::invalid_argument("--abstraction FP is required");
  const auto t0 = std::chrono::steady_clock::now();
  auto bk = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(a.abstraction, "", a.abs_dir));
  const double load_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  nlhe::GameSettings s = l.settings;
  s.blueprint = l.bp;
  s.buckets = bk;
  s.prune_c = a.prune_c;
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = a.mode == "deterministic" ? gs::mccfr::Mode::kDeterministic : gs::mccfr::Mode::kHogwild;
  o.seed = a.seed;
  o.iterations_per_round = a.T;
  o.batch = a.batch;
  o.epoch_iterations = a.epoch_rounds * a.T;
  o.pruning.enabled = a.pruning;
  o.pruning.start_iteration = a.prune_start * a.T;
  const int threads = a.threads > 0 ? a.threads : gs::default_thread_count();
  const auto t1 = std::chrono::steady_clock::now();
  nlhe::Engine e(rules::PreflopTree(*l.tree), s, nullptr, o, threads);
  const double alloc_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
  const double to_mbb = 1000.0 / double(l.tree->spot().bb);
  std::printf("blueprint %s: %d seats, abstraction %s (%u/%u/%u buckets, loaded in %.1f s), store %.3f GB "
              "(allocated in %.1f s), %llu infoset-actions, %d threads, %s, T %llu, batch %u, epoch %llu rounds, "
              "pruning %s\n",
              a.spot.c_str(), l.tree->seats(), bk->fingerprint().c_str(), bk->buckets(0), bk->buckets(1),
              bk->buckets(2), load_s, double(e.store_bytes()) / 1e9, alloc_s, (unsigned long long)e.infoset_actions(),
              threads, a.mode.c_str(), (unsigned long long)a.T, a.batch, (unsigned long long)a.epoch_rounds,
              a.pruning ? ("on from round " + std::to_string(a.prune_start)).c_str() : "off");
  std::printf("%8s %12s %9s %10s %9s %9s %9s %9s %9s %8s %s\n", "rounds", "iterations", "seconds", "it/s",
              "apr_mbb", "apr_pre", "apr_flop", "apr_turn", "apr_riv", "pruned%", "root EV mbb (se)");
  const nlhe::PreflopGame& g = e.game();
  const gs::mccfr::PublicTree& pt = g.tree();
  double train_s = 0;
  uint64_t done = 0;
  for (uint64_t target : a.report) {
    if (target <= done) continue;
    const auto ts = std::chrono::steady_clock::now();
    e.run_rounds(target - done);
    const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - ts).count();
    train_s += dt;
    const uint64_t its = (target - done) * a.T;
    done = target;
    // Average positive regret (sum over infosets of max_a R+ / W, per hand, mean over seats), split by street.
    std::array<double, 4> part{};
    for (uint32_t i = 0; i < pt.size(); ++i) {
      const auto& n = pt.nodes[i];
      if (n.kind != gs::mccfr::NodeKind::kDecision) continue;
      double sum = 0;
      for (uint32_t c = 0; c < n.num_classes; ++c) {
        const float* r = e.regrets(i, c);
        float m = 0;
        for (uint32_t k = 0; k < n.num_children; ++k) m = std::max(m, r[k]);
        sum += m;
      }
      part[size_t(g.street_slot(i) + 1)] += sum;
    }
    const double W = e.weight(), seats = double(l.tree->seats());
    for (double& x : part) x = x / W / seats * to_mbb;
    const double apr = part[0] + part[1] + part[2] + part[3];
    const auto st = e.stats();
    // The engine's pruned_pct: of the actions at flop and turn decisions in traversals that prune.
    const double pruned = st.prunable_actions ? 100.0 * double(st.pruned_actions) / double(st.prunable_actions) : 0;
    const auto prof = e.average_profile();
    const auto rv = nlhe::root_values(g, nlhe::Policy{prof, &e.postflop_policy()}, a.deals, a.seed + 7919, &e.pool());
    std::string evs;
    char buf[96];
    for (int q = 0; q < l.tree->seats(); ++q) {
      std::snprintf(buf, sizeof buf, "%s%.0f(%.0f)", q ? " " : "", rv.mean[size_t(q)] * to_mbb, rv.se[size_t(q)] * to_mbb);
      evs += buf;
    }
    std::printf("%8llu %12llu %9.1f %10.0f %9.2f %9.2f %9.2f %9.2f %9.2f %8.2f %s\n", (unsigned long long)target,
                (unsigned long long)e.iteration(), train_s, double(its) / dt, apr, part[0], part[1], part[2], part[3],
                pruned, evs.c_str());
    std::fflush(stdout);
  }
  std::printf("peak RSS %.0f MB\n", peak_rss_mb());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.cmd == "size") return cmd_size(a);
    if (a.cmd == "train") return cmd_train(a);
    std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc10_blueprint: %s\n", e.what());
    return 1;
  }
}
