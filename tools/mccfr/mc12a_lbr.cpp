// mc12a_lbr: local best response (LBR) against heads-up nlhe_mccfr blueprints (MC12a; docs/design/mc12a.md, V7).
//
//   mc12a_lbr train --spot FILE --abstraction FP [--abs-dir D] [--threads t] [--T n] [--batch b]
//                   [--mode hogwild|deterministic] [--seed s] [--epoch-rounds e] [--report r1,r2,..] <lbr options>
//       Trains the heads-up blueprint of a preflop-rooted spot (a gs.spot/2 or gs.spotdoc/2 file with tree.postflop
//       entries; as mc10_blueprint train) and runs LBR at each report point (rounds of T MCCFR iterations): the
//       responder's winnings in either seat and their mean (the lower bound on the exploitability), mbb/hand with
//       standard errors, the deals and the seconds. FP is "sha256:<hex>" (a gs.abs/1 file in --abs-dir or the
//       cache) or "synthetic:mod:F,T,R".
//   mc12a_lbr file SOLUTION [--abstraction-file F] <lbr options> [--path P] [--json OUT]
//       LBR of a saved heads-up solution (gs.sol/2 nlhe_blueprint or nlhe_preflop, opened through gs::api:
//       Solution::lbr); --path <flop root>/D<flop> measures that subgame only. Prints the gs.lbr/1 report's numbers
//       (and writes it whole with --json).
//
//   <lbr options>: --deals n (default 100000; each played in both seats) --lbr-seed s --lbr-threads t
//                  --extra "25,150" (the responder's extra bet sizes, pot %) --preflop lbr|call
//                  --equity calling_range|range --tables-dir D (preflop lbr: hu_class.gseq) --max-seconds x
//                  --paper (also the paper's variant, preflop call and range equity, on the same strategy)
//
//   The defaults are V7's headline variant (mc12a.md §5): preflop "lbr" with calling_range equity. The library's
//   (nlhe::LbrOptions, gs::api::LbrQuery) default is the paper's, preflop "call" with range equity; --paper adds it
//   at every report point, so one run gives both numbers for the same blueprint.
//
// MC12b (docs/design/mc12b.md):
//   * 3+ seats (train and file) run the multiway LBR: every seat in turn against the blueprint, with a self-play
//     baseline on the same deals; per seat value, self and gain, and the sum of the gains (a lower bound on
//     NashConv). --samples K (opponent-hand tuples per decision, 256), --boards R (completions per tuple, 16).
//     --equity and --extra do not apply; --paper adds preflop "call".
//   * train --h2h-prev: from the second report point on, AIVAT head-to-head of the blueprint (A) against the
//     previous point's (B), A in every seat in turn: mbb/hand with its error, the plain Monte Carlo estimate, the
//     unbiasedness check and the variance factor. --h2h-deals n (default 20000), --preflop-boards m (64).
//   mc12a_lbr h2h A.gsol B.gsol [--abstraction-file-a F] [--abstraction-file-b F] [--deals n] [--lbr-seed s]
//                   [--lbr-threads t] [--max-seconds x] [--preflop-boards m] [--hero-seats ids] [--json OUT]
//       AIVAT head-to-head of two saved solutions of the same spot and tree (gs::api Solution::head_to_head):
//       prints the gs.h2h/1 report's numbers and writes it with --json.
#include <sys/resource.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/equity/tables.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/aivat.hpp"
#include "mccfr_engine/lbr.hpp"
#include "mccfr_engine/lbr_multiway.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "spot/spot.hpp"

namespace nlhe = gs::mccfr::nlhe;
namespace rules = gs::mccfr::rules;
using nlohmann::json;

namespace {

struct Args {
  std::string cmd, spot, abstraction, abs_dir, mode = "hogwild", file, abs_file, path, json_out;
  int threads = 0;
  uint64_t T = 16384, seed = 1, epoch_rounds = 64;
  uint32_t batch = 1024;
  std::vector<uint64_t> report{10, 100};
  // LBR
  int64_t deals = 100000;
  uint64_t lbr_seed = 1;
  int lbr_threads = 0;
  std::string extra, preflop = "lbr", equity = "calling_range", tables_dir;  // V7's headline variant
  double max_seconds = 0;
  bool paper = false;  // also the paper's variant (preflop call, range)
  // MC12b
  int samples = 256, boards = 16, preflop_boards = 64;
  bool h2h_prev = false;
  int64_t h2h_deals = 20000;
  std::string file_b, abs_file_b, hero_seats;
};

std::vector<uint64_t> list_u64(const std::string& s) {
  std::vector<uint64_t> v;
  std::stringstream ss(s);
  std::string x;
  while (std::getline(ss, x, ',')) v.push_back(std::stoull(x));
  return v;
}

Args parse(int argc, char** argv) {
  if (argc < 2) throw std::invalid_argument("usage: mc12a_lbr train --spot FILE ... | file SOLUTION ... | h2h A B ...");
  Args a;
  a.cmd = argv[1];
  int i = 2;
  if (a.cmd == "file") {
    if (argc < 3) throw std::invalid_argument("usage: mc12a_lbr file SOLUTION ...");
    a.file = argv[2];
    i = 3;
  } else if (a.cmd == "h2h") {
    if (argc < 4) throw std::invalid_argument("usage: mc12a_lbr h2h A.gsol B.gsol ...");
    a.file = argv[2];
    a.file_b = argv[3];
    i = 4;
  }
  for (; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(k + " needs a value");
      return argv[++i];
    };
    if (k == "--spot") a.spot = val();
    else if (k == "--abstraction") a.abstraction = val();
    else if (k == "--abs-dir") a.abs_dir = val();
    else if (k == "--abstraction-file") a.abs_file = val();
    else if (k == "--threads") a.threads = std::stoi(val());
    else if (k == "--T") a.T = std::stoull(val());
    else if (k == "--batch") a.batch = uint32_t(std::stoul(val()));
    else if (k == "--mode") a.mode = val();
    else if (k == "--seed") a.seed = std::stoull(val());
    else if (k == "--epoch-rounds") a.epoch_rounds = std::stoull(val());
    else if (k == "--report") a.report = list_u64(val());
    else if (k == "--deals") a.deals = std::llround(std::stod(val()));
    else if (k == "--lbr-seed") a.lbr_seed = std::stoull(val());
    else if (k == "--lbr-threads") a.lbr_threads = std::stoi(val());
    else if (k == "--extra") a.extra = val();
    else if (k == "--preflop") a.preflop = val();
    else if (k == "--equity") a.equity = val();
    else if (k == "--tables-dir") a.tables_dir = val();
    else if (k == "--max-seconds") a.max_seconds = std::stod(val());
    else if (k == "--path") a.path = val();
    else if (k == "--json") a.json_out = val();
    else if (k == "--paper") a.paper = true;
    else if (k == "--samples") a.samples = std::stoi(val());
    else if (k == "--boards") a.boards = std::stoi(val());
    else if (k == "--preflop-boards") a.preflop_boards = std::stoi(val());
    else if (k == "--h2h-prev") a.h2h_prev = true;
    else if (k == "--h2h-deals") a.h2h_deals = std::llround(std::stod(val()));
    else if (k == "--abstraction-file-a") a.abs_file = val();
    else if (k == "--abstraction-file-b") a.abs_file_b = val();
    else if (k == "--hero-seats") a.hero_seats = val();
    else throw std::invalid_argument("unknown option " + k);
  }
  if (a.preflop != "call" && a.preflop != "lbr") throw std::invalid_argument("--preflop call|lbr");
  if (a.equity != "range" && a.equity != "calling_range") throw std::invalid_argument("--equity range|calling_range");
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

double peak_rss_mb() {
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
  return double(ru.ru_maxrss) / 1e6;
#else
  return double(ru.ru_maxrss) / 1e3;
#endif
}

// The LBR variants a run measures: the chosen one, then (--paper) the paper's.
struct Variant {
  std::string preflop, equity;
  std::string name() const { return preflop + "/" + equity; }
};
std::vector<Variant> variants(const Args& a) {
  std::vector<Variant> v{{a.preflop, a.equity}};
  if (a.paper && !(a.preflop == "call" && a.equity == "range")) v.push_back({"call", "range"});
  return v;
}

nlhe::LbrOptions lbr_options(const Args& a, const Variant& v, const gs::equity::HuClassTable* table) {
  nlhe::LbrOptions o;
  o.deals = a.deals;
  o.seed = a.lbr_seed;
  o.max_seconds = a.max_seconds;
  o.extra_bets = a.extra;
  o.preflop = v.preflop == "lbr" ? nlhe::LbrPreflop::kLbr : nlhe::LbrPreflop::kCall;
  o.equity = v.equity == "calling_range" ? nlhe::LbrEquity::kCallingRange : nlhe::LbrEquity::kRange;
  o.preflop_table = table;
  return o;
}

void print_warnings(const std::vector<std::string>& w) {
  for (const std::string& x : w) std::fprintf(stderr, "mc12a_lbr: warning: %s\n", x.c_str());
}

// MC12b: the report points of a training run with the multiway LBR (3+ seats) or MC12a's (heads-up), and with
// --h2h-prev AIVAT against the previous point's blueprint. One JSON entry per measurement ("measure").
int train_mc12b(const Args& a, nlhe::Engine& e, const rules::PreflopTree& tree, bool multiway) {
  const int threads = e.threads();
  const double to_mbb = 1000.0 / double(tree.spot().bb);
  const int n = tree.seats();
  std::unique_ptr<gs::equity::HuClassTable> table;
  if (!multiway && a.preflop == "lbr") {
    const auto f = a.tables_dir.empty() ? gs::equity::ensure_table(gs::equity::TableKind::kHuClass)
                                        : std::filesystem::path(a.tables_dir) /
                                              gs::equity::table_file_name(gs::equity::TableKind::kHuClass);
    table = std::make_unique<gs::equity::HuClassTable>(gs::equity::read_hu_class(f));
  }
  std::vector<std::string> pre{a.preflop};
  if (a.paper && a.preflop != "call") pre.push_back("call");
  std::printf("%s: %lld deals x %d seats (+ self-play), preflop %s%s, %d samples x %d boards, seed %llu, %d threads%s\n",
              multiway ? "multiway LBR" : "LBR", (long long)a.deals, n, pre[0].c_str(), pre.size() > 1 ? " and call" : "",
              a.samples, a.boards, (unsigned long long)a.lbr_seed, a.lbr_threads > 0 ? a.lbr_threads : threads,
              a.h2h_prev ? "; head-to-head against the previous point (AIVAT)" : "");
  gs::ThreadPool pool(gs::ThreadPoolOptions{a.lbr_threads > 0 ? a.lbr_threads : threads, 0,
                                            gs::ThreadQos::kUserInitiated});
  struct Prev {
    uint64_t rounds = 0;
    std::vector<double> profile;
    std::unique_ptr<nlhe::PostflopPolicy> post;
  };
  std::unique_ptr<Prev> prev;
  double train_s = 0;
  uint64_t done = 0;
  json out = json::array();
  for (uint64_t target : a.report) {
    if (target <= done) continue;
    const auto ts = std::chrono::steady_clock::now();
    e.run_rounds(target - done);
    train_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - ts).count();
    done = target;
    const auto prof = e.average_profile();
    const nlhe::Policy pol{prof, e.game().has_postflop() ? &e.postflop_policy() : nullptr};
    for (const std::string& p : pre) {
      json j = {{"rounds", target}, {"iterations", e.iteration()}, {"train_s", train_s}, {"preflop", p}};
      if (multiway) {
        nlhe::MwLbrOptions o;
        o.deals = a.deals;
        o.seed = a.lbr_seed;
        o.max_seconds = a.max_seconds;
        o.samples = a.samples;
        o.boards = a.boards;
        o.preflop = p == "lbr" ? nlhe::LbrPreflop::kLbr : nlhe::LbrPreflop::kCall;
        const nlhe::MwLbrResult r = nlhe::multiway_local_best_response(e.game(), pol, o, &pool);
        std::printf("%8llu rounds %12llu it %8.1f s  LBR[%s] %8.1f +- %6.1f mbb  gain sum %8.1f +- %6.1f  (%lld deals, "
                    "%.1f s)\n",
                    (unsigned long long)target, (unsigned long long)e.iteration(), train_s, p.c_str(), r.lbr * to_mbb,
                    r.lbr_se * to_mbb, r.gain_sum * to_mbb, r.gain_sum_se * to_mbb, (long long)r.deals, r.seconds);
        json seats = json::array();
        for (size_t h = 0; h < r.responder_seats.size(); ++h) {
          std::printf("      seat %d: value %8.1f +- %6.1f, self %8.1f +- %6.1f, gain %8.1f +- %6.1f mbb\n",
                      r.responder_seats[h], r.value[h] * to_mbb, r.se[h] * to_mbb, r.self[h] * to_mbb,
                      r.self_se[h] * to_mbb, r.gain[h] * to_mbb, r.gain_se[h] * to_mbb);
          seats.push_back({{"seat", r.responder_seats[h]},
                           {"value_mbb", r.value[h] * to_mbb},
                           {"se_mbb", r.se[h] * to_mbb},
                           {"self_mbb", r.self[h] * to_mbb},
                           {"self_se_mbb", r.self_se[h] * to_mbb},
                           {"gain_mbb", r.gain[h] * to_mbb},
                           {"gain_se_mbb", r.gain_se[h] * to_mbb}});
        }
        j.update({{"measure", "lbr_multiway"},
                  {"lbr_mbb", r.lbr * to_mbb},
                  {"se_mbb", r.lbr_se * to_mbb},
                  {"gain_sum_mbb", r.gain_sum * to_mbb},
                  {"gain_sum_se_mbb", r.gain_sum_se * to_mbb},
                  {"seats", seats},
                  {"samples", a.samples},
                  {"boards", a.boards},
                  {"deals", r.deals},
                  {"timed_out", r.timed_out},
                  {"lbr_s", r.seconds}});
      } else {
        const Variant v{p, p == a.preflop ? a.equity : "range"};
        const nlhe::LbrResult r = nlhe::local_best_response(e.game(), pol, lbr_options(a, v, table.get()), &pool);
        print_warnings(r.warnings);
        std::printf("%8llu rounds %12llu it %8.1f s  LBR[%s] %8.1f +- %6.1f mbb  seats %8.1f / %8.1f  (%lld deals, "
                    "%.1f s)\n",
                    (unsigned long long)target, (unsigned long long)e.iteration(), train_s, v.name().c_str(),
                    r.lbr * to_mbb, r.lbr_se * to_mbb, r.value[0] * to_mbb, r.value[1] * to_mbb, (long long)r.deals,
                    r.seconds);
        j.update({{"measure", "lbr"},
                  {"equity", v.equity},
                  {"lbr_mbb", r.lbr * to_mbb},
                  {"se_mbb", r.lbr_se * to_mbb},
                  {"seat_mbb", {r.value[0] * to_mbb, r.value[1] * to_mbb}},
                  {"seat_se_mbb", {r.se[0] * to_mbb, r.se[1] * to_mbb}},
                  {"deals", r.deals},
                  {"timed_out", r.timed_out},
                  {"lbr_s", r.seconds}});
      }
      std::fflush(stdout);
      out.push_back(j);
    }
    if (a.h2h_prev) {
      if (prev) {
        nlhe::H2hOptions o;
        o.deals = a.h2h_deals;
        o.seed = a.lbr_seed;
        o.max_seconds = a.max_seconds;
        o.preflop_boards = a.preflop_boards;
        const nlhe::H2hResult r = nlhe::head_to_head({&e.game(), pol}, {&e.game(), {prev->profile, prev->post.get()}},
                                                     o, &pool);
        std::printf("%8llu rounds vs %llu: AIVAT %8.1f +- %6.1f mbb, plain %8.1f +- %6.1f, diff z %+.2f, variance "
                    "factor %.1f (%lld deals, %.1f s)\n",
                    (unsigned long long)target, (unsigned long long)prev->rounds, r.mean * to_mbb, r.mean_se * to_mbb,
                    r.plain_mean * to_mbb, r.plain_mean_se * to_mbb, r.diff_se > 0 ? r.diff / r.diff_se : 0.0,
                    r.variance_factor, (long long)r.deals, r.seconds);
        json seats = json::array();
        for (size_t h = 0; h < r.hero_seats.size(); ++h)
          seats.push_back({{"seat", r.hero_seats[h]},
                           {"value_mbb", r.value[h] * to_mbb},
                           {"se_mbb", r.se[h] * to_mbb},
                           {"plain_mbb", r.plain[h] * to_mbb},
                           {"plain_se_mbb", r.plain_se[h] * to_mbb},
                           {"variance_factor", r.variance_factor_seat[h]}});
        out.push_back({{"measure", "h2h_prev"},
                       {"rounds", target},
                       {"previous_rounds", prev->rounds},
                       {"iterations", e.iteration()},
                       {"value_mbb", r.mean * to_mbb},
                       {"se_mbb", r.mean_se * to_mbb},
                       {"plain_mbb", r.plain_mean * to_mbb},
                       {"plain_se_mbb", r.plain_mean_se * to_mbb},
                       {"diff_z", r.diff_se > 0 ? r.diff / r.diff_se : 0.0},
                       {"variance_factor", r.variance_factor},
                       {"seats", seats},
                       {"deals", r.deals},
                       {"timed_out", r.timed_out},
                       {"h2h_s", r.seconds}});
        std::fflush(stdout);
      }
      prev = std::make_unique<Prev>();
      prev->rounds = target;
      prev->profile = prof;
      if (e.game().has_postflop()) prev->post = nlhe::copy_postflop_policy(e.game(), e.postflop_policy());
    }
  }
  std::printf("peak RSS %.0f MB\n", peak_rss_mb());
  if (!a.json_out.empty()) std::ofstream(a.json_out) << out.dump(2) << "\n";
  return 0;
}

int cmd_train(const Args& a) {
  if (a.spot.empty()) throw std::invalid_argument("--spot FILE is required");
  if (a.abstraction.empty()) throw std::invalid_argument("--abstraction FP is required");
  const gs::spot::CheckResult cr = gs::spot::check_preflop(read_spot(a.spot));
  if (const auto* e = cr.first_error()) throw std::runtime_error(a.spot + ": " + e->pointer + ": " + e->message);
  rules::CompileResult comp = rules::compile_json(cr.normalized_json);
  if (!comp.ok) throw std::runtime_error("the preflop tree does not compile");
  const rules::PreflopTree tree = std::move(comp.tree);
  const bool multiway = tree.seats() > 2;  // MC12b: the multiway LBR
  const json n = json::parse(cr.normalized_json);
  for (const json& s : n["seats"])
    if (s.contains("range")) throw std::runtime_error("mc12a_lbr train: full ranges only");
  nlhe::GameSettings s;
  const json& rk = n["game"]["rake"];
  s.rake = gs::spot::rake_rule(rk.dump());  // pct, cap, no flop no drop and cap tiers (UA5)
  s.blueprint = std::make_shared<const nlhe::Blueprint>(tree, cr.normalized_json);
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(a.abstraction, "", a.abs_dir));
  std::unique_ptr<gs::equity::HuClassTable> table;
  if (a.preflop == "lbr" && !multiway) {  // the only variant that uses it (--paper's is "call"; multiway samples)
    const auto f = a.tables_dir.empty() ? gs::equity::ensure_table(gs::equity::TableKind::kHuClass)
                                        : std::filesystem::path(a.tables_dir) /
                                              gs::equity::table_file_name(gs::equity::TableKind::kHuClass);
    table = std::make_unique<gs::equity::HuClassTable>(gs::equity::read_hu_class(f));
  }
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = a.mode == "deterministic" ? gs::mccfr::Mode::kDeterministic : gs::mccfr::Mode::kHogwild;
  o.seed = a.seed;
  o.iterations_per_round = a.T;
  o.batch = a.batch;
  o.epoch_iterations = a.epoch_rounds * a.T;
  const int threads = a.threads > 0 ? a.threads : gs::default_thread_count();
  nlhe::Engine e(rules::PreflopTree(tree), s, nullptr, o, threads);
  const double to_mbb = 1000.0 / double(tree.spot().bb);
  std::printf("blueprint %s: abstraction %s (%u/%u/%u buckets), store %.3f GB, %d threads, %s, T %llu, batch %u\n",
              a.spot.c_str(), s.buckets->fingerprint().c_str(), s.buckets->buckets(0), s.buckets->buckets(1),
              s.buckets->buckets(2), double(e.store_bytes()) / 1e9, threads, a.mode.c_str(),
              (unsigned long long)a.T, a.batch);
  if (multiway || a.h2h_prev) return train_mc12b(a, e, tree, multiway);
  const std::vector<Variant> vs = variants(a);
  std::string vnames;
  for (const Variant& v : vs) vnames += (vnames.empty() ? "" : ", ") + v.name();
  std::printf("LBR: %lld deals x 2 seats, variants (preflop/equity) %s, extra sizes \"%s\", seed %llu, %d threads\n",
              (long long)a.deals, vnames.c_str(), a.extra.c_str(), (unsigned long long)a.lbr_seed,
              a.lbr_threads > 0 ? a.lbr_threads : threads);
  std::printf("%8s %12s %9s %-20s %10s %10s %10s %10s %8s %8s %s\n", "rounds", "iterations", "train_s", "variant",
              "lbr_mbb", "se", "seat0_mbb", "seat1_mbb", "deals", "lbr_s",
              "responder fold/cc/bet flop+turn+river; unmapped");
  gs::ThreadPool lbr_pool(gs::ThreadPoolOptions{a.lbr_threads > 0 ? a.lbr_threads : threads, 0,
                                                gs::ThreadQos::kUserInitiated});
  bool warned = false;
  double train_s = 0;
  uint64_t done = 0;
  json out = json::array();
  for (uint64_t target : a.report) {
    if (target <= done) continue;
    const auto ts = std::chrono::steady_clock::now();
    e.run_rounds(target - done);
    train_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - ts).count();
    done = target;
    const auto prof = e.average_profile();
    for (const Variant& v : vs) {
      const nlhe::LbrResult r = nlhe::local_best_response(e.game(), nlhe::Policy{prof, &e.postflop_policy()},
                                                          lbr_options(a, v, table.get()), &lbr_pool);
      if (!warned) print_warnings(r.warnings);
      warned = true;
      std::array<int64_t, 3> post{};
      for (int st = 1; st < 4; ++st)
        for (int k = 0; k < 3; ++k) post[size_t(k)] += r.actions[size_t(st)][size_t(k)];
      std::printf("%8llu %12llu %9.1f %-20s %10.1f %10.1f %10.1f %10.1f %8lld %8.1f %lld/%lld/%lld; %lld in %lld runs "
                  "(%.1f mbb)\n",
                  (unsigned long long)target, (unsigned long long)e.iteration(), train_s, v.name().c_str(),
                  r.lbr * to_mbb, r.lbr_se * to_mbb, r.value[0] * to_mbb, r.value[1] * to_mbb, (long long)r.deals,
                  r.seconds, (long long)post[0], (long long)post[1], (long long)post[2], (long long)r.unmapped,
                  (long long)r.unmapped_runs, r.unmapped_value * to_mbb);
      std::fflush(stdout);
      out.push_back({{"rounds", target},
                     {"iterations", e.iteration()},
                     {"train_s", train_s},
                     {"preflop", v.preflop},
                     {"equity", v.equity},
                     {"lbr_mbb", r.lbr * to_mbb},
                     {"se_mbb", r.lbr_se * to_mbb},
                     {"seat_mbb", {r.value[0] * to_mbb, r.value[1] * to_mbb}},
                     {"seat_se_mbb", {r.se[0] * to_mbb, r.se[1] * to_mbb}},
                     {"deals", r.deals},
                     {"timed_out", r.timed_out},
                     {"unmapped_decisions", r.unmapped},
                     {"unmapped_runs", r.unmapped_runs},
                     {"unmapped_value_mbb", r.unmapped_value * to_mbb},
                     {"lbr_s", r.seconds}});
    }
  }
  std::printf("peak RSS %.0f MB\n", peak_rss_mb());
  if (!a.json_out.empty()) std::ofstream(a.json_out) << out.dump(2) << "\n";
  return 0;
}

int cmd_file(const Args& a) {
  gs::api::Status st;
  gs::api::OpenOptions oo;
  oo.load_mode = gs::api::kLoadBrowseOnly;
  oo.abstraction_file = a.abs_file;
  gs::api::Solution* sol = gs::api::solution_open(a.file, oo, st);
  if (!sol) throw std::runtime_error("cannot open " + a.file + ": " + st.message);
  json reports = json::array();
  for (const Variant& v : variants(a)) {
    gs::api::LbrQuery q;
    q.deals = a.deals;
    q.seed = a.lbr_seed;
    q.threads = a.lbr_threads;
    q.max_seconds = a.max_seconds;
    q.extra_sizes = a.extra;
    q.preflop = v.preflop;
    q.equity = v.equity;
    q.path = a.path;
    q.tables_dir = a.tables_dir;
    q.samples = a.samples;
    q.boards = a.boards;
    const gs::api::LbrReport r = sol->lbr(q);
    if (!r.status.ok()) {
      gs_api_solution_release(sol);
      throw std::runtime_error("lbr: " + r.status.message);
    }
    const json rep = json::parse(r.report_json);
    if (reports.empty()) {
      std::vector<std::string> w;
      for (const json& x : rep["warnings"]) w.push_back(x.get<std::string>());
      print_warnings(w);
    }
    if (rep.value("multiway", false)) {  // MC12b: every seat, with the self-play baseline and the gains
      std::printf("%s [preflop %s]: multiway LBR %.1f +- %.1f mbb/hand, gain sum %.1f +- %.1f (a lower bound on "
                  "NashConv), %lld deals x %zu seats, %.1f s\n",
                  a.file.c_str(), v.preflop.c_str(), r.lbr_mbb, r.se_mbb, rep["gain_sum_mbb"].get<double>(),
                  rep["gain_sum_se_mbb"].get<double>(), (long long)r.deals, rep["seats"].size(), r.seconds);
      for (const json& x : rep["seats"])
        std::printf("    seat %s: value %.1f +- %.1f, self %.1f +- %.1f, gain %.1f +- %.1f mbb\n", x["seat"].dump().c_str(),
                    x["value_mbb"].get<double>(), x["se_mbb"].get<double>(), x["self_mbb"].get<double>(),
                    x["self_se_mbb"].get<double>(), x["gain_mbb"].get<double>(), x["gain_se_mbb"].get<double>());
      std::printf("%s\n", rep["note"].get<std::string>().c_str());
      reports.push_back(rep);
      continue;
    }
    std::printf("%s%s [%s]: LBR %.1f +- %.1f mbb/hand (seat %s %.1f +- %.1f, seat %s %.1f +- %.1f), %lld deals x 2, "
                "%.1f s; unmapped %lld in %lld runs (%.1f mbb)\n",
                a.file.c_str(), a.path.empty() ? "" : (" " + a.path).c_str(), v.name().c_str(), r.lbr_mbb, r.se_mbb,
                rep["seats"][0]["seat"].dump().c_str(), rep["seats"][0]["value_mbb"].get<double>(),
                rep["seats"][0]["se_mbb"].get<double>(), rep["seats"][1]["seat"].dump().c_str(),
                rep["seats"][1]["value_mbb"].get<double>(), rep["seats"][1]["se_mbb"].get<double>(),
                (long long)r.deals, r.seconds, (long long)rep["unmapped_decisions"].get<int64_t>(),
                (long long)rep["unmapped_runs"].get<int64_t>(), rep["unmapped_value_mbb"].get<double>());
    std::printf("%s\n", rep["note"].get<std::string>().c_str());
    reports.push_back(rep);
  }
  gs_api_solution_release(sol);
  // One variant: its gs.lbr/1 report; with --paper: {"reports": [headline, paper]}.
  if (!a.json_out.empty())
    std::ofstream(a.json_out) << (reports.size() == 1 ? reports[0] : json{{"reports", reports}}).dump(2) << "\n";
  return 0;
}

// MC12b: AIVAT head-to-head of two saved solutions (Solution::head_to_head).
int cmd_h2h(const Args& a) {
  gs::api::Status st;
  gs::api::OpenOptions oa, ob;
  oa.load_mode = ob.load_mode = gs::api::kLoadBrowseOnly;
  oa.abstraction_file = a.abs_file;
  ob.abstraction_file = a.abs_file_b;
  gs::api::Solution* sa = gs::api::solution_open(a.file, oa, st);
  if (!sa) throw std::runtime_error("cannot open " + a.file + ": " + st.message);
  gs::api::Solution* sb = gs::api::solution_open(a.file_b, ob, st);
  if (!sb) {
    gs_api_solution_release(sa);
    throw std::runtime_error("cannot open " + a.file_b + ": " + st.message);
  }
  gs::api::H2hQuery q;
  q.deals = a.deals;
  q.seed = a.lbr_seed;
  q.threads = a.lbr_threads;
  q.max_seconds = a.max_seconds;
  q.preflop_boards = a.preflop_boards;
  q.hero_seats = a.hero_seats;
  const gs::api::H2hReport r = sa->head_to_head(*sb, q);
  gs_api_solution_release(sa);
  gs_api_solution_release(sb);
  if (!r.status.ok()) throw std::runtime_error("head-to-head: " + r.status.message);
  const json rep = json::parse(r.report_json);
  std::printf("%s (A) vs %s (B): A wins %.1f +- %.1f mbb/hand (AIVAT); plain Monte Carlo %.1f +- %.1f; diff z %+.2f; "
              "variance factor %.1f; %lld deals, %.1f s\n",
              a.file.c_str(), a.file_b.c_str(), r.value_mbb, r.se_mbb, r.plain_mbb, r.plain_se_mbb,
              rep["diff_z"].get<double>(), r.variance_factor, (long long)r.deals, r.seconds);
  for (const json& x : rep["seats"])
    std::printf("    A as %s: %.1f +- %.1f mbb (plain %.1f +- %.1f), factor %.1f\n", x["seat"].dump().c_str(),
                x["value_mbb"].get<double>(), x["se_mbb"].get<double>(), x["plain_mbb"].get<double>(),
                x["plain_se_mbb"].get<double>(), x["variance_factor"].get<double>());
  std::printf("%s\n", rep["note"].get<std::string>().c_str());
  if (!a.json_out.empty()) std::ofstream(a.json_out) << rep.dump(2) << "\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.cmd == "train") return cmd_train(a);
    if (a.cmd == "file") return cmd_file(a);
    if (a.cmd == "h2h") return cmd_h2h(a);
    std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc12a_lbr: %s\n", e.what());
    return 1;
  }
}
