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
#include "mccfr_engine/lbr.hpp"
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
};

std::vector<uint64_t> list_u64(const std::string& s) {
  std::vector<uint64_t> v;
  std::stringstream ss(s);
  std::string x;
  while (std::getline(ss, x, ',')) v.push_back(std::stoull(x));
  return v;
}

Args parse(int argc, char** argv) {
  if (argc < 2) throw std::invalid_argument("usage: mc12a_lbr train --spot FILE ... | file SOLUTION ...");
  Args a;
  a.cmd = argv[1];
  int i = 2;
  if (a.cmd == "file") {
    if (argc < 3) throw std::invalid_argument("usage: mc12a_lbr file SOLUTION ...");
    a.file = argv[2];
    i = 3;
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

int cmd_train(const Args& a) {
  if (a.spot.empty()) throw std::invalid_argument("--spot FILE is required");
  if (a.abstraction.empty()) throw std::invalid_argument("--abstraction FP is required");
  const gs::spot::CheckResult cr = gs::spot::check_preflop(read_spot(a.spot));
  if (const auto* e = cr.first_error()) throw std::runtime_error(a.spot + ": " + e->pointer + ": " + e->message);
  rules::CompileResult comp = rules::compile_json(cr.normalized_json);
  if (!comp.ok) throw std::runtime_error("the preflop tree does not compile");
  const rules::PreflopTree tree = std::move(comp.tree);
  if (tree.seats() != 2) throw std::runtime_error("mc12a_lbr: a heads-up spot (2 seats)");
  const json n = json::parse(cr.normalized_json);
  for (const json& s : n["seats"])
    if (s.contains("range")) throw std::runtime_error("mc12a_lbr train: full ranges only");
  nlhe::GameSettings s;
  const json& rk = n["game"]["rake"];
  s.rake.rate = rk.value("pct", 0.0) / 100.0;
  s.rake.cap = rk.contains("cap") ? rk["cap"].get<double>() : std::numeric_limits<double>::infinity();
  s.rake.no_flop_no_drop = rk.value("no_flop_no_drop", true);
  s.blueprint = std::make_shared<const nlhe::Blueprint>(tree, cr.normalized_json);
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(a.abstraction, "", a.abs_dir));
  std::unique_ptr<gs::equity::HuClassTable> table;
  if (a.preflop == "lbr") {  // the only variant that uses it (--paper's is "call")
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

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.cmd == "train") return cmd_train(a);
    if (a.cmd == "file") return cmd_file(a);
    std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc12a_lbr: %s\n", e.what());
    return 1;
  }
}
