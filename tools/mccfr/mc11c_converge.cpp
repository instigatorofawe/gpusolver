// mc11c_converge: convergence curves of preflop trainers at one abstraction (MC11c step 1; docs/design/mc11c.md §4).
//
//   mc11c_converge --game pushfold|hu-leaf|reduced|full [game] [trainer] [budget] [measures] [output]
//
// Games (mc11c.md §1):
//   pushfold  heads-up push/fold at --stack BB (default 10). Exact reference: pushfold_exact (DCFR to --fw-target).
//   hu-leaf   --spot FILE's preflop rules on two seats (BB, SB) at --stack BB (default 100), flop roots as leaves
//             (--leaf eqr|equity, default eqr): mc8_eqr hu's game. Exact reference as for pushfold.
//   reduced   --spot FILE (a heads-up blueprint: hu_100bb_blueprint.ispot) over the card abstraction --abstraction FP
//             (--abs-dir D; "synthetic:mod:F,T,R" for no file), restricted to K flops: --flops K (the first K canonical
//             flops of bench/canonical_flops.hpp, weighted by their class sizes) or --boards Kd7h2c,AsQs3d (equal
//             weights). Measured exactly by the flop-set evaluator (hu_flops_eval.hpp). Optional --lean (one bet size
//             a street, raise cap 1) and --stack BB make it smaller.
//   full      --spot FILE --abstraction FP: the whole blueprint; distances to --ref and MC19 root values only.
// Trainer: --trainer es (nlhe_mccfr's ES; --mode hogwild|deterministic --T n --batch b --epoch-rounds e (0 = no
//   discounting) --discount-until it --pass-every P --average per-node|swa|pass --threads t), class-cfr
//   (pushfold / hu-leaf: pushfold_exact's DCFR, --cfr-per-step n iterations a step) or fw (MC11c step 2, mc11c.md
//   §10: the full-width blueprint trainer, every game; --cfr-per-step n iterations a step). fw's class tables: the
//   full deck's on pushfold, hu-leaf and full, the flop set's on reduced (flop_set_class_tables, built once). fw
//   options: --fw-preflop dcfr|cfr+ (default dcfr), --backend cpu|hybrid (the flop-root engines; hybrid: the
//   build's GPU device) with --gpu-fraction f --gpu-memory-gb g (hybrid only; the budget over all engines, split
//   evenly; default: the device's free memory when the engines are built),
//   --flops-per-iter m (flops drawn an iteration, the same for every root; 0 = full width over the flop set),
//   --resident R (engines kept built per root; 0 = all), --fw-threads t (each engine's and T0's pools; default
//   --threads). --game full needs both --flops-per-iter and --resident (the 1,755 canonical flops at full width do
//   not fit, mc11c.md §10.5); the flop draw's seed is the run's --seed.
// Budget, per seed: --seconds S or --iterations I; --snapshots N log-spaced from --first X (seconds or iterations;
//   default budget / 1000) to the budget, by --schedule time|iterations (default time when --seconds is given). Only
//   step() is timed (fw: not its construction, which builds the engines; printed as build_s). --seeds n runs seeds --seed, --seed + 1, ... one after the other (the seed spread).
// Reference: pushfold / hu-leaf compute theirs. reduced / full: --ref FILE (a profile written by --save-ref FILE, the
//   last snapshot of the first seed, from a long run of any trainer); without one only the exact and seed measures.
// Measures: --ir-sweeps n (reduced: abstract best-response sweeps, default 1; 0 = none), --no-pr (skip the
//   perfect-recall best response), --eval-threads t, --edge-gap-bb x, --min-reach p; full: --value-deals n
//   (default 2^18), --value-se chips (0: spend the deals), --value-seconds s.
// Output: "csv,..." rows per snapshot and "pair,..." rows per seed pair to stdout (headers first); --csv FILE (both
//   kinds), --json FILE (every row and the setup). Every snapshot stands for one schedule point (`point`: the last
//   one its budget reached); seed pairs compare snapshots at the same point, so a point that one step of a seed
//   crossed together with the next has no pair row.
// Gate: --max-nashconv-mbb x exits 1 unless every seed's last snapshot has nashconv_mbb <= x (the exact NashConv on
//   pushfold and hu-leaf, the perfect-recall bound on reduced; refused on full, which has none).
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "canonical_flops.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/converge.hpp"
#include "mccfr_engine/converge_fw.hpp"
#include "mccfr_engine/hu_flops_eval.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "spot/spot.hpp"

namespace pf = gs::pushfold;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
namespace cv = gs::mccfr::nlhe::converge;
using nlohmann::json;

namespace {

const double kNaN = std::numeric_limits<double>::quiet_NaN();

struct Args {
  std::string game, spot, leaf = "eqr", abstraction, abs_dir, boards, tables_dir, trainer = "es", ref, save_ref;
  std::string csv, json_out, label = "run", schedule, average = "per-node", mode;
  double stack_bb = 0, seconds = 0, iterations = 0, first = 0, fw_target = 1e-6, edge_gap_bb = 0.05, min_reach = 1e-3;
  int flops = 1, snapshots = 8, seeds = 1, threads = 0, eval_threads = 0, ir_sweeps = 1;
  bool pr = true, lean = false;
  uint64_t seed = 1, T = 0, epoch_rounds = 64, discount_until = 0, pass_every = 16;
  uint32_t batch = 1024;
  bool epoch_given = false;
  int64_t cfr_per_step = 10, value_deals = int64_t(1) << 18;
  double value_se = 0, value_seconds = 0;
  double max_nashconv_mbb = kNaN;  // the gate (NaN: none)
  cv::FwArgs fw;                   // --trainer fw
  bool fw_given = false, fw_threads_given = false;
  cv::FwGame fw_game() const {
    return game == "reduced" ? cv::FwGame::kFlopSet : game == "full" ? cv::FwGame::kFull : cv::FwGame::kClass;
  }
};

[[noreturn]] void usage(const std::string& why) {
  throw std::invalid_argument(why + " (see the header of tools/mccfr/mc11c_converge.cpp)");
}

// Game (d)'s flops for the full-width trainer: the 1,755 canonical flops weighted by their class sizes (the whole
// deal: buckets and classes are suit-isomorphism invariant, mc11c.md §10.5).
std::vector<nlhe::GameSettings::Flop> canonical_flop_set() {
  std::vector<nlhe::GameSettings::Flop> out;
  for (const auto& f : gs::bench::canonical_flops()) out.push_back({f.cards, double(f.multiplicity)});
  return out;
}

Args parse(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) usage(k + " needs a value");
      return argv[++i];
    };
    if (k == "--game") a.game = val();
    else if (k == "--spot") a.spot = val();
    else if (k == "--leaf") a.leaf = val();
    else if (k == "--stack") a.stack_bb = std::stod(val());
    else if (k == "--abstraction") a.abstraction = val();
    else if (k == "--abs-dir") a.abs_dir = val();
    else if (k == "--flops") a.flops = std::stoi(val());
    else if (k == "--boards") a.boards = val();
    else if (k == "--lean") a.lean = true;
    else if (k == "--tables-dir") a.tables_dir = val();
    else if (k == "--trainer") a.trainer = val();
    else if (k == "--mode") a.mode = val();
    else if (k == "--T") a.T = uint64_t(std::stod(val()));
    else if (k == "--batch") a.batch = uint32_t(std::stoul(val()));
    else if (k == "--epoch-rounds") {
      a.epoch_rounds = std::stoull(val());
      a.epoch_given = true;
    } else if (k == "--discount-until") a.discount_until = uint64_t(std::stod(val()));
    else if (k == "--pass-every") a.pass_every = std::stoull(val());
    else if (k == "--average") a.average = val();
    else if (k == "--seed") a.seed = std::stoull(val());
    else if (k == "--seeds") a.seeds = std::stoi(val());
    else if (k == "--threads") a.threads = std::stoi(val());
    else if (k == "--eval-threads") a.eval_threads = std::stoi(val());
    else if (k == "--cfr-per-step") a.cfr_per_step = std::stoll(val());
    else if (k == "--seconds") a.seconds = std::stod(val());
    else if (k == "--iterations") a.iterations = std::stod(val());
    else if (k == "--snapshots") a.snapshots = std::stoi(val());
    else if (k == "--first") a.first = std::stod(val());
    else if (k == "--schedule") a.schedule = val();
    else if (k == "--ref") a.ref = val();
    else if (k == "--save-ref") a.save_ref = val();
    else if (k == "--fw-target") a.fw_target = std::stod(val());
    else if (k == "--ir-sweeps") a.ir_sweeps = std::stoi(val());
    else if (k == "--no-pr") a.pr = false;
    else if (k == "--edge-gap-bb") a.edge_gap_bb = std::stod(val());
    else if (k == "--min-reach") a.min_reach = std::stod(val());
    else if (k == "--value-deals") a.value_deals = int64_t(std::stod(val()));
    else if (k == "--value-se") a.value_se = std::stod(val());
    else if (k == "--value-seconds") a.value_seconds = std::stod(val());
    else if (k == "--csv") a.csv = val();
    else if (k == "--json") a.json_out = val();
    else if (k == "--label") a.label = val();
    else if (k == "--max-nashconv-mbb") a.max_nashconv_mbb = std::stod(val());
    else if (k == "--fw-preflop") a.fw.preflop = val(), a.fw_given = true;
    else if (k == "--fw-postflop-avg") a.fw.postflop_avg = val(), a.fw_given = true;
    else if (k == "--backend") a.fw.backend = val(), a.fw_given = true;
    else if (k == "--gpu-fraction") a.fw.gpu_fraction = std::stod(val()), a.fw_given = true;
    else if (k == "--gpu-memory-gb") a.fw.gpu_memory_gb = std::stod(val()), a.fw_given = true;
    else if (k == "--flops-per-iter") a.fw.flops_per_iteration = std::stoi(val()), a.fw_given = true;
    else if (k == "--resident") a.fw.resident = std::stoi(val()), a.fw_given = true;
    else if (k == "--fw-threads") a.fw.threads = std::stoi(val()), a.fw_given = a.fw_threads_given = true;
    else usage("unknown option " + k);
  }
  if (a.game != "pushfold" && a.game != "hu-leaf" && a.game != "reduced" && a.game != "full")
    usage("--game pushfold|hu-leaf|reduced|full");
  if (a.game != "pushfold" && a.spot.empty()) usage("--spot FILE is required for --game " + a.game);
  if ((a.game == "reduced" || a.game == "full") && a.abstraction.empty()) usage("--abstraction FP is required");
  if (a.trainer != "es" && a.trainer != "class-cfr" && a.trainer != "fw") usage("--trainer es|class-cfr|fw");
  if (a.fw_given && a.trainer != "fw")
    usage("--fw-preflop, --fw-postflop-avg, --backend, --gpu-fraction, --gpu-memory-gb, --flops-per-iter, --resident "
          "and --fw-threads are --trainer fw options");
  if (a.game == "full" && std::isfinite(a.max_nashconv_mbb)) usage("--max-nashconv-mbb: --game full has no NashConv");
  if (a.trainer == "class-cfr" && (a.game == "reduced" || a.game == "full"))
    usage("--trainer class-cfr solves the class games (pushfold, hu-leaf) only");
  if ((a.seconds > 0) == (a.iterations > 0)) usage("give one of --seconds or --iterations");
  if (a.schedule.empty()) a.schedule = a.seconds > 0 ? "time" : "iterations";
  if (a.schedule != "time" && a.schedule != "iterations") usage("--schedule time|iterations");
  if (a.schedule == "time" && a.seconds <= 0) usage("--schedule time needs --seconds");
  if (a.schedule == "iterations" && a.iterations <= 0) usage("--schedule iterations needs --iterations");
  if (a.snapshots < 1 || a.seeds < 1) usage("--snapshots and --seeds must be at least 1");
  if (a.leaf != "eqr" && a.leaf != "equity") usage("--leaf eqr|equity");
  if (a.flops < 1 || a.flops > 1755) usage("--flops must be in [1, 1755]");
  if (a.threads <= 0) a.threads = gs::default_thread_count();
  if (a.eval_threads <= 0) a.eval_threads = a.threads;
  if (a.stack_bb <= 0) a.stack_bb = a.game == "pushfold" ? 10 : 0;
  if (!a.fw_threads_given) a.fw.threads = a.threads;
  if (a.trainer == "fw")  // validated here, before any table or abstraction is loaded
    (void)cv::fw_options(a.fw_game(), a.fw, a.seed,
                         a.fw_game() == cv::FwGame::kFull ? canonical_flop_set() : std::vector<nlhe::GameSettings::Flop>{});
  return a;
}

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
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

json read_spot(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw std::runtime_error("cannot read " + path);
  json j = json::parse(f);
  if (j.contains("spot")) j = j["spot"];
  if (!j.is_object() || j.value("schema", "") != "gs.spot/2") throw std::runtime_error(path + ": not a gs.spot/2 spot");
  return j;
}

rules::PreflopTree compile(const std::string& spot) {
  rules::CompileResult cr = rules::compile_json(spot);
  if (!cr.ok) {
    std::string msg = "the spot does not compile:";
    for (const auto& d : cr.diagnostics)
      if (d.severity >= rules::Diagnostic::kError) msg += " " + d.pointer + ": " + d.message + ";";
    throw std::invalid_argument(msg);
  }
  return std::move(cr.tree);
}

// ---------------------------------------------------------------------------------------------------------------
// The game

struct Setup {
  std::string key;  // identifies the game for reference files
  std::unique_ptr<rules::PreflopTree> tree;
  nlhe::GameSettings settings;
  std::unique_ptr<nlhe::PreflopGame> game;  // evaluation (reduced, full)
  pf::ClassTables tables;
  std::unique_ptr<pf::ClassGame> cg;  // pushfold, hu-leaf
  std::shared_ptr<gs::equity::HuComboTable> combo;
  std::unique_ptr<nlhe::HuFlopsEvaluator> fe;  // reduced
  double bb = 100;
  bool post = false;
  std::string flops_desc;
};

std::string table_dir_file(const Args& a, gs::equity::TableKind k, bool required) {
  const std::string name(gs::equity::table_file_name(k));
  if (!a.tables_dir.empty()) {
    const auto p = std::filesystem::path(a.tables_dir) / name;
    if (std::filesystem::exists(p)) return p.string();
    if (required) throw std::runtime_error("missing " + p.string());
    return {};
  }
  gs::equity::EnsureOptions eo;
  eo.generate = required;
  try {
    return gs::equity::ensure_table(k, eo).string();
  } catch (const std::exception&) {
    if (required) throw;
    return {};
  }
}

// The full deck's heads-up class tables (the class games' terminals; the full-width trainer's on game (d)).
pf::ClassTables full_deck_tables(const Args& a) {
  return !a.tables_dir.empty() ? pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, a.tables_dir)
                               : pf::load_equity_tables(2, pf::TerminalModel::kTrueGame, {});
}

void setup_class_game(const Args& a, Setup& s, const std::string& spot_json) {
  s.tree = std::make_unique<rules::PreflopTree>(compile(spot_json));
  s.bb = double(s.tree->spot().bb);
  s.tables = full_deck_tables(a);
  s.cg = std::make_unique<pf::ClassGame>(*s.tree, s.tables, pf::TerminalModel::kTrueGame);
  const nlhe::EqrNeeds need = nlhe::eqr_needs(*s.tree);
  if (need.leaves) {
    const auto hu = gs::equity::read_hu_class(table_dir_file(a, gs::equity::TableKind::kHuClass, true));
    s.settings.leaf = nlhe::make_leaf_equity(hu, nullptr);
  }
  // Exact heads-up showdowns in expectation where the combo table is at hand (else dealt boards: the same game in
  // expectation, more variance).
  const std::string combo = table_dir_file(a, gs::equity::TableKind::kHuCombo, false);
  if (!combo.empty()) {
    s.combo = std::make_shared<gs::equity::HuComboTable>(gs::equity::read_hu_combo(combo));
    s.settings.hu_combo = s.combo.get();
  }
  std::printf("# showdowns in ES: %s\n", s.combo ? "exact heads-up expectation (hu_combo)" : "dealt boards");
}

std::vector<nlhe::GameSettings::Flop> flop_set(const Args& a, std::string& desc) {
  std::vector<nlhe::GameSettings::Flop> out;
  if (!a.boards.empty()) {
    std::stringstream ss(a.boards);
    std::string b;
    while (std::getline(ss, b, ',')) {
      const auto c = gs::parse_cards(b);
      if (!c || c->size() != 3) usage("--boards: three cards per flop (" + b + ")");
      out.push_back({{(*c)[0], (*c)[1], (*c)[2]}, 1.0});
      desc += (desc.empty() ? "" : ",") + b;
    }
    return out;
  }
  const auto all = gs::bench::canonical_flops();
  for (int i = 0; i < a.flops; ++i) {
    const auto& f = all[size_t(i)];
    out.push_back({f.cards, double(f.multiplicity)});
    std::string b;
    for (gs::Card c : f.cards) b += gs::card_string(c);
    desc += (desc.empty() ? "" : ",") + b + "x" + std::to_string(f.multiplicity);
  }
  return out;
}

void lean_postflop(json& spot) {
  for (json& entry : spot["tree"]["postflop"]) {
    json& e = entry["tree"];
    for (const char* st : {"flop", "turn", "river"})
      for (json& r : e["sizes"][st]) {
        r["bet"] = std::string(st) == "flop" ? "50" : "75";
        r["raise"] = "3x";
      }
    e["raise_cap"] = {1, 1, 1};
  }
}

Setup make_setup(const Args& a, gs::ThreadPool& eval_pool) {
  Setup s;
  if (a.game == "pushfold") {
    const std::array<double, 2> st{a.stack_bb, a.stack_bb};
    const rules::RulesSpot sp = pf::pushfold_spot(2, st, 0.0);
    setup_class_game(a, s, pf::pushfold_spot_json(sp));
    s.key = "pushfold:" + std::to_string(a.stack_bb);
    return s;
  }
  json spot = read_spot(a.spot);
  if (a.game == "hu-leaf") {
    const int64_t bb = spot["game"].value("bb", int64_t(100));
    const double stack_bb = a.stack_bb > 0 ? a.stack_bb : 100;
    const int64_t stack = int64_t(std::llround(stack_bb * double(bb)));
    spot["seats"] = json::array({{{"id", "BB"}, {"stack", stack}}, {{"id", "SB"}, {"stack", stack}}});
    spot["tree"]["max_postflop_players"] = 2;
    spot["tree"]["leaf_model"] = {{"kind", a.leaf}};
    spot["tree"].erase("postflop");
    setup_class_game(a, s, spot.dump());
    s.key = "hu-leaf:" + a.leaf + ":" + std::to_string(stack_bb) + ":" +
            std::to_string(rules::fnv1a64(rules::tree_v2_bytes(*s.tree)));
    return s;
  }
  // reduced, full: a heads-up blueprint over the card abstraction.
  if (a.stack_bb > 0) {
    const int64_t bb = spot["game"].value("bb", int64_t(100));
    for (json& seat : spot["seats"]) seat["stack"] = int64_t(std::llround(a.stack_bb * double(bb)));
  }
  if (a.lean) lean_postflop(spot);
  const gs::spot::CheckResult r = gs::spot::check_preflop(spot.dump());
  if (const auto* e = r.first_error()) throw std::runtime_error(a.spot + ": " + e->pointer + ": " + e->message);
  s.tree = std::make_unique<rules::PreflopTree>(compile(r.normalized_json));
  if (s.tree->seats() != 2) throw std::invalid_argument("reduced / full: a heads-up blueprint spot");
  s.bb = double(s.tree->spot().bb);
  const json n = json::parse(r.normalized_json);
  const json& rk = n["game"]["rake"];
  s.settings.rake.rate = rk.value("pct", 0.0) / 100.0;
  s.settings.rake.cap = rk.contains("cap") ? rk["cap"].get<double>() : std::numeric_limits<double>::infinity();
  s.settings.rake.no_flop_no_drop = rk.value("no_flop_no_drop", true);
  s.settings.blueprint = std::make_shared<const nlhe::Blueprint>(*s.tree, r.normalized_json);
  const double t0 = now();
  s.settings.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(a.abstraction, "", a.abs_dir));
  std::printf("# abstraction %s loaded in %.1f s (%u / %u / %u buckets)\n", s.settings.buckets->fingerprint().c_str(),
              now() - t0, s.settings.buckets->buckets(0), s.settings.buckets->buckets(1),
              s.settings.buckets->buckets(2));
  s.post = true;
  if (a.game == "reduced") s.settings.flops = flop_set(a, s.flops_desc);
  s.game = std::make_unique<nlhe::PreflopGame>(*s.tree, s.settings);
  s.key = a.game + ":" + std::to_string(rules::fnv1a64(rules::tree_v2_bytes(*s.tree))) + ":" +
          std::to_string(s.game->tree().size()) + ":" + s.settings.buckets->fingerprint() + ":" + s.flops_desc;
  if (a.game == "reduced") {
    const double t1 = now();
    s.fe = std::make_unique<nlhe::HuFlopsEvaluator>(*s.game, &eval_pool);
    std::printf("# flop-set evaluator: %d flops (%s), %lld river nodes, tables %.1f MB, built in %.1f s\n",
                s.fe->flops(), s.flops_desc.c_str(), (long long)s.fe->river_nodes(), double(s.fe->bytes()) / 1e6,
                now() - t1);
  }
  return s;
}

// ---------------------------------------------------------------------------------------------------------------
// Reference files: the average profile of one snapshot (preflop classes, postflop bucket rows).

constexpr char kMagic[8] = {'G', 'S', 'M', 'C', '1', '1', 'C', 'R'};

void save_ref(const std::string& path, const Setup& s, const std::vector<double>& pre, const nlhe::PostflopPolicy* post,
              const json& meta) {
  std::vector<float> rows;
  if (s.post) {
    const auto& t = s.game->tree();
    double tmp[gs::mccfr::kMaxActions];
    for (uint32_t i = s.game->preflop_nodes(); i < t.size(); ++i) {
      const auto& nd = t.node(i);
      if (nd.kind != gs::mccfr::NodeKind::kDecision) continue;
      for (uint32_t b = 0; b < nd.num_classes; ++b) {
        post->row(i, b, tmp);
        for (uint32_t x = 0; x < nd.num_children; ++x) rows.push_back(float(tmp[x]));
      }
    }
  }
  json m = meta;
  m["key"] = s.key;
  const std::string head = m.dump();
  std::ofstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot write " + path);
  const uint64_t hl = head.size(), np = pre.size(), nr = rows.size();
  f.write(kMagic, 8);
  f.write(reinterpret_cast<const char*>(&hl), 8);
  f.write(head.data(), std::streamsize(hl));
  f.write(reinterpret_cast<const char*>(&np), 8);
  f.write(reinterpret_cast<const char*>(pre.data()), std::streamsize(np * 8));
  f.write(reinterpret_cast<const char*>(&nr), 8);
  f.write(reinterpret_cast<const char*>(rows.data()), std::streamsize(nr * 4));
  if (!f) throw std::runtime_error("write failed: " + path);
}

struct Loaded {
  json meta;
  std::vector<double> pre;
  std::unique_ptr<nlhe::TablePolicy> post;
};
Loaded load_ref(const std::string& path, const Setup& s) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot read " + path);
  char m[8];
  f.read(m, 8);
  if (!f || std::memcmp(m, kMagic, 8) != 0) throw std::runtime_error(path + ": not an mc11c reference");
  uint64_t hl = 0, np = 0, nr = 0;
  f.read(reinterpret_cast<char*>(&hl), 8);
  std::string head(hl, '\0');
  f.read(head.data(), std::streamsize(hl));
  Loaded l;
  l.meta = json::parse(head);
  if (l.meta.value("key", "") != s.key)
    throw std::runtime_error(path + ": a reference of another game (" + l.meta.value("key", "") + ", want " + s.key + ")");
  f.read(reinterpret_cast<char*>(&np), 8);
  l.pre.resize(np);
  f.read(reinterpret_cast<char*>(l.pre.data()), std::streamsize(np * 8));
  f.read(reinterpret_cast<char*>(&nr), 8);
  std::vector<float> rows(nr);
  f.read(reinterpret_cast<char*>(rows.data()), std::streamsize(nr * 4));
  if (!f) throw std::runtime_error(path + ": truncated");
  if (s.post) l.post = std::make_unique<nlhe::TablePolicy>(*s.game, std::move(rows));
  return l;
}

// ---------------------------------------------------------------------------------------------------------------
// Measures

struct Measured {
  double nc = kNaN, g0 = kNaN, g1 = kNaN, nc_ir = kNaN, gi0 = kNaN, gi1 = kNaN, v0 = kNaN, v1 = kNaN;
  cv::PreflopValues values;
  double eval_s = 0;
};

Measured measure(const Args& a, const Setup& s, const std::vector<double>& pre, const nlhe::PostflopPolicy* post,
                 gs::ThreadPool& pool, uint64_t value_seed) {
  Measured m;
  const double t0 = now();
  const double mbb = 1000.0 / s.bb;
  if (s.cg) {
    const pf::Evaluation ev = pf::evaluate_exact(*s.cg, pre, &pool);
    m.nc = ev.nash_conv_bb * 1000;
    m.g0 = ev.gain_bb[0] * 1000;
    m.g1 = ev.gain_bb[1] * 1000;
    m.v0 = ev.value_bb[0] * 1000;
    m.v1 = ev.value_bb[1] * 1000;
    m.values = cv::values_of(*s.cg, pre, ev);
  } else if (s.fe) {
    nlhe::FlopsEvalOptions o;
    o.pr_best_response = a.pr;
    o.ir_sweeps = a.ir_sweeps;
    const nlhe::FlopsEval ev = s.fe->evaluate(nlhe::Policy{pre, post}, o);
    if (a.pr) {
      m.nc = ev.nash_conv_pr() * mbb;
      m.g0 = (ev.br_pr[0] - ev.value[0]) * mbb;
      m.g1 = (ev.br_pr[1] - ev.value[1]) * mbb;
    }
    if (a.ir_sweeps > 0) {
      m.nc_ir = ev.nash_conv_ir() * mbb;
      m.gi0 = (ev.br_ir[0] - ev.value[0]) * mbb;
      m.gi1 = (ev.br_ir[1] - ev.value[1]) * mbb;
    }
    m.v0 = ev.value[0] * mbb;
    m.v1 = ev.value[1] * mbb;
    m.values = cv::values_of(*s.tree, ev);
  } else {
    nlhe::ValueOptions vo;
    vo.max_deals = a.value_deals;
    vo.se_target = a.value_se;
    vo.max_seconds = a.value_seconds;
    const int32_t root = 0;
    const nlhe::NodeValues nv = nlhe::node_values(*s.game, nlhe::Policy{pre, post}, std::span<const int32_t>(&root, 1),
                                                  {}, vo, value_seed, &pool);
    m.values = cv::values_of_root(*s.game, nv);
    double v[2] = {0, 0};
    for (int seat = 0; seat < 2; ++seat)
      for (int c = 0; c < 169; ++c)
        if (std::isfinite(m.values.class_value[size_t(seat)][size_t(c)]))
          v[seat] += m.values.class_prob[size_t(seat)][size_t(c)] * m.values.class_value[size_t(seat)][size_t(c)];
    m.v0 = v[0] * mbb;
    m.v1 = v[1] * mbb;
  }
  m.eval_s = now() - t0;
  return m;
}

struct Row {
  int seed = 0, snap = 0, point = 0;  // point: the schedule point the snapshot stands for (cv::run_schedule)
  double train_s = 0, proxy = kNaN;
  uint64_t iters = 0;
  Measured m;
  bool have_ref = false;
  cv::StrategyDistance sd;
  cv::EvDistance evd;
  std::vector<double> profile;
};

std::string f6(double x) {
  if (!std::isfinite(x)) return "nan";
  char b[64];
  std::snprintf(b, sizeof b, "%.6g", x);
  return b;
}

const char* kCsvHead =
    "csv,label,game,trainer,seed,snap,point,train_s,iterations,proxy_mbb,nashconv_mbb,gain0_mbb,gain1_mbb,nashconv_ir_mbb,"
    "gain_ir0_mbb,gain_ir1_mbb,value0_mbb,value1_mbb,l1,l1_edge,edge_share,worst_l1,ev_mean_mbb,ev_max_mbb,"
    "ev_se_mbb,node_ev_mbb,eval_s,worst";
const char* kPairHead =
    "pair,label,game,trainer,seed_a,seed_b,point,train_s_a,train_s_b,l1,l1_edge,edge_share,worst_l1,ev_mean_mbb,"
    "ev_max_mbb,ev_se_mbb,node_ev_mbb,worst";

std::string csv_row(const Args& a, const Row& r) {
  std::ostringstream o;
  o << "csv," << a.label << "," << a.game << "," << a.trainer << "," << r.seed << "," << r.snap << "," << r.point << ","
    << f6(r.train_s)
    << "," << r.iters << "," << f6(r.proxy) << "," << f6(r.m.nc) << "," << f6(r.m.g0) << "," << f6(r.m.g1) << ","
    << f6(r.m.nc_ir) << "," << f6(r.m.gi0) << "," << f6(r.m.gi1) << "," << f6(r.m.v0) << "," << f6(r.m.v1) << ",";
  if (r.have_ref)
    o << f6(r.sd.l1) << "," << f6(r.sd.l1_edge) << "," << f6(r.sd.edge_share) << "," << f6(r.sd.worst_l1) << ","
      << f6(r.evd.mean_abs_mbb) << "," << f6(r.evd.max_abs_mbb) << "," << f6(r.evd.mean_se_mbb) << ","
      << f6(r.evd.node_mean_abs_mbb);
  else
    o << "nan,nan,nan,nan,nan,nan,nan,nan";
  o << "," << f6(r.m.eval_s) << ",\"" << (r.have_ref ? r.sd.worst + " | ev " + r.evd.worst : std::string()) << "\"";
  return o.str();
}

json row_json(const Row& r) {
  json j = {{"seed", r.seed},       {"snap", r.snap},     {"point", r.point}, {"train_s", r.train_s},
            {"iterations", r.iters},
            {"proxy_mbb", r.proxy}, {"nashconv_mbb", r.m.nc}, {"gain_mbb", {r.m.g0, r.m.g1}},
            {"nashconv_ir_mbb", r.m.nc_ir}, {"gain_ir_mbb", {r.m.gi0, r.m.gi1}}, {"value_mbb", {r.m.v0, r.m.v1}},
            {"eval_s", r.m.eval_s}};
  if (r.have_ref) {
    j["l1"] = r.sd.l1;
    j["l1_edge"] = r.sd.l1_edge;
    j["edge_share"] = r.sd.edge_share;
    j["worst_l1"] = r.sd.worst_l1;
    j["worst"] = r.sd.worst;
    j["ev_mean_mbb"] = r.evd.mean_abs_mbb;
    j["ev_max_mbb"] = r.evd.max_abs_mbb;
    j["ev_worst"] = r.evd.worst;
    j["ev_se_mbb"] = r.evd.mean_se_mbb;
    j["node_ev_mbb"] = r.evd.node_mean_abs_mbb;
    json nodes = json::array();
    for (const auto& n : r.sd.nodes) nodes.push_back({{"path", n.path}, {"reach", n.reach}, {"l1", n.l1}});
    j["nodes"] = nodes;
  }
  // NaN is not JSON: nlohmann writes null.
  return j;
}

int run(const Args& a) {
  gs::ThreadPool eval_pool(gs::ThreadPoolOptions{a.eval_threads, 0, gs::ThreadQos::kUserInitiated});
  gs::ThreadPool train_pool(gs::ThreadPoolOptions{a.threads, 0, gs::ThreadQos::kUserInitiated});
  Setup s = make_setup(a, eval_pool);
  const rules::PreflopTree& tree = *s.tree;
  std::printf("# game %s: %lld preflop decisions, %lld actions, %lld flop roots; public nodes %zu; key %s\n",
              a.game.c_str(), (long long)tree.counts().decisions, (long long)tree.counts().actions,
              (long long)tree.counts().flop_roots, s.game ? s.game->tree().size() : tree.size(), s.key.c_str());

  // The reference.
  cv::DistanceOptions dopt;
  dopt.bb = s.bb;
  dopt.edge_gap_bb = a.edge_gap_bb;
  dopt.min_reach = a.min_reach;
  bool have_ref = false;
  std::vector<double> ref_pre;
  cv::PreflopValues ref_values;
  std::unique_ptr<nlhe::TablePolicy> ref_post;
  json ref_info;
  if (s.cg) {
    pf::SolveOptions so;
    so.max_iterations = 1000000;
    so.target_nash_conv_bb = a.fw_target;
    so.check_every = 200;
    so.pool = &eval_pool;
    const pf::SolveResult fw = pf::solve(*s.cg, so);
    ref_pre = fw.profile;
    ref_values = cv::values_of(*s.cg, ref_pre, fw.eval);
    have_ref = true;
    ref_info = {{"kind", "full width (pushfold_exact DCFR)"},
                {"iterations", fw.iterations},
                {"nashconv_mbb", fw.eval.nash_conv_bb * 1000},
                {"value_mbb", {fw.eval.value_bb[0] * 1000, fw.eval.value_bb[1] * 1000}},
                {"seconds", fw.seconds}};
    std::printf("# reference: full width, %lld iterations, NashConv %.3g mbb, values %.4f / %.4f mbb, %.1f s\n",
                (long long)fw.iterations, fw.eval.nash_conv_bb * 1000, fw.eval.value_bb[0] * 1000,
                fw.eval.value_bb[1] * 1000, fw.seconds);
  } else if (!a.ref.empty()) {
    Loaded l = load_ref(a.ref, s);
    ref_pre = std::move(l.pre);
    ref_post = std::move(l.post);
    const Measured rm = measure(a, s, ref_pre, ref_post.get(), eval_pool, 0x5245465645ULL);
    ref_values = rm.values;
    have_ref = true;
    ref_info = l.meta;
    ref_info["measured"] = {{"nashconv_mbb", rm.nc}, {"nashconv_ir_mbb", rm.nc_ir}, {"value_mbb", {rm.v0, rm.v1}},
                            {"eval_s", rm.eval_s}};
    std::printf("# reference %s: %s; NashConv PR %s / IR %s mbb, values %s / %s mbb (%.1f s)\n", a.ref.c_str(),
                l.meta.dump().c_str(), f6(rm.nc).c_str(), f6(rm.nc_ir).c_str(), f6(rm.v0).c_str(), f6(rm.v1).c_str(),
                rm.eval_s);
  }
  // The edge set by values only where the reference's action values are exact.
  const bool exact_values = have_ref && ref_values.action_se.empty();
  // The deal's joint class distribution: the flop set's on (c) (its card removal), else the full deck's.
  const std::span<const double> pair_prob =
      s.fe ? std::span<const double>(s.fe->class_pair_prob()) : std::span<const double>();
  std::printf("# distances: edge gap %g bb, worst-class reach floor %g, class weights %s\n", a.edge_gap_bb, a.min_reach,
              s.fe ? "of the flop set's deal" : "of the full deck");
  cv::DistanceBasis basis;
  if (have_ref) {
    basis = cv::make_basis(tree, ref_pre, exact_values ? &ref_values : nullptr, dopt, pair_prob);
    double es = 0, w = 0;
    for (size_t i = 0; i < basis.weight.size(); ++i) {
      w += basis.weight[i];
      if (basis.edge[i]) es += basis.weight[i];
    }
    std::printf("# distance basis: edge infosets %.2f%% of the reach-weighted range (%s)\n", w > 0 ? 100 * es / w : 0.0,
                basis.edge_by_values ? "near-indifferent by the reference's values" : "mixed in the reference");
  }

  // The full-width trainer's class tables (once for every seed: on (c) they are an enumeration over the flops).
  pf::ClassTables fw_tables;
  std::vector<nlhe::GameSettings::Flop> fw_flops;
  json fw_info;
  if (a.trainer == "fw") {
    const double t0 = now();
    const cv::FwGame g = a.fw_game();
    if (g == cv::FwGame::kFull) {
      s.tables = full_deck_tables(a);
      fw_flops = canonical_flop_set();
    }
    fw_tables = cv::fw_class_tables(g, s.settings, &s.tables, &eval_pool);
    const double ts = now() - t0;
    std::printf("# fw: %s game, class tables %s (%.1f s)%s\n", cv::fw_game_name(g),
                g == cv::FwGame::kFlopSet ? "of the flop set" : "of the full deck", ts,
                g == cv::FwGame::kFull ? ", 1,755 canonical flops weighted by class size" : "");
    fw_info = {{"game", cv::fw_game_name(g)},
               {"postflop_avg", a.fw.postflop_avg},
               {"tables_s", ts},
               {"seeds", json::array()}};
  }

  // Snapshot schedule.
  const bool by_time = a.schedule == "time";
  const double budget = by_time ? a.seconds : a.iterations;
  const double first = a.first > 0 ? std::min(a.first, budget) : budget / 1000.0;
  const std::vector<double> sched = cv::snapshot_schedule(first, budget, a.snapshots);

  std::printf("%s\n%s\n", kCsvHead, kPairHead);
  std::ofstream csv;
  if (!a.csv.empty()) {
    csv.open(a.csv);
    csv << kCsvHead << "\n" << kPairHead << "\n";
  }
  std::vector<std::vector<Row>> rows(size_t(a.seeds));
  std::vector<std::vector<int>> points(size_t(a.seeds));
  for (int si = 0; si < a.seeds; ++si) {
    const uint64_t seed = a.seed + uint64_t(si);
    std::unique_ptr<cv::ConvergeTrainer> tr;
    nlhe::FwOptions fwo;
    if (a.trainer == "fw") {
      fwo = cv::fw_options(a.fw_game(), a.fw, seed, fw_flops);
      const double t0 = now();
      tr = cv::make_fw_trainer(tree, s.settings, fw_tables, fwo, a.cfr_per_step, s.game.get());
      const double build_s = now() - t0;
      const nlhe::FullWidthTrainer* fw = cv::full_width_of(*tr);
      if (si == 0 && fw) std::printf("%s\n", cv::fw_describe(*fw, fwo).c_str());
      std::printf("# fw seed %llu: built in %.2f s, %lld iterations a step\n", (unsigned long long)seed, build_s,
                  (long long)std::max<int64_t>(a.cfr_per_step, 1));
      fw_info["seeds"].push_back({{"seed", seed}, {"build_s", build_s}});
      if (si == 0 && fw) fw_info["setup"] = cv::fw_describe(*fw, fwo).substr(6);  // without "# fw: "
    } else if (a.trainer == "class-cfr") {
      pf::SolveOptions so;
      so.pool = &train_pool;
      tr = cv::make_class_cfr_trainer(*s.cg, so, a.cfr_per_step);
    } else {
      gs::mccfr::TrainerOptions o = nlhe::default_options(tree.counts().flop_roots > 0);
      if (!a.mode.empty())
        o.mode = a.mode == "deterministic" ? gs::mccfr::Mode::kDeterministic : gs::mccfr::Mode::kHogwild;
      o.seed = seed;
      const uint64_t ratio = o.epoch_iterations / o.iterations_per_round;  // the default epoch in rounds (1 or 64)
      if (a.T > 0) o.iterations_per_round = a.T;
      o.batch = uint32_t(std::min<uint64_t>(a.batch, o.iterations_per_round));
      o.epoch_iterations = (a.epoch_given ? a.epoch_rounds : ratio) * o.iterations_per_round;
      o.discount_until = a.discount_until;
      o.pass_every = a.pass_every;
      o.average = a.average == "swa"    ? gs::mccfr::AveragePolicy::kAllSwa
                  : a.average == "pass" ? gs::mccfr::AveragePolicy::kAllPass
                                        : gs::mccfr::AveragePolicy::kPerNode;
      if (si == 0)
        std::printf("# es: mode %s, T %llu, batch %u, epoch %llu iterations, discount until %llu, pass every %llu, "
                    "average %s, %d threads\n",
                    gs::mccfr::mode_name(o.mode), (unsigned long long)o.iterations_per_round, o.batch,
                    (unsigned long long)o.epoch_iterations, (unsigned long long)o.discount_until,
                    (unsigned long long)o.pass_every, a.average.c_str(), a.threads);
      tr = cv::make_es_trainer(rules::PreflopTree(tree), s.settings, o, a.threads);
    }
    double train_s = 0;
    int snap = 0;
    auto progress = [&] { return by_time ? train_s : double(tr->iterations()); };
    auto step = [&] {
      const double t0 = now();
      tr->step();
      train_s += now() - t0;
    };
    auto snapshot = [&](int point) {
      Row r;
      r.seed = int(seed);
      r.snap = snap++;
      r.point = point;
      r.train_s = train_s;
      r.iters = tr->iterations();
      r.proxy = tr->proxy_mbb();
      r.profile = tr->preflop_profile();
      const nlhe::PostflopPolicy* post = tr->postflop();
      r.m = measure(a, s, r.profile, post, eval_pool, 0x56414cULL + uint64_t(r.snap));
      if (have_ref) {
        r.have_ref = true;
        r.sd = cv::strategy_distance(tree, r.profile, ref_pre, basis);
        r.evd = cv::ev_distance(tree, r.profile, r.m.values, ref_pre, ref_values, basis, s.bb);
      }
      const std::string line = csv_row(a, r);
      std::printf("%s\n", line.c_str());
      std::fflush(stdout);
      if (csv) csv << line << "\n" << std::flush;
      if (point + 1 == int(sched.size()) && si == 0 && !a.save_ref.empty()) {
        json meta = {{"label", a.label}, {"trainer", tr->name()}, {"seed", seed}, {"iterations", r.iters},
                     {"train_s", r.train_s}};
        save_ref(a.save_ref, s, r.profile, post, meta);
        std::printf("# saved the reference %s (%llu iterations, %.1f s)\n", a.save_ref.c_str(),
                    (unsigned long long)r.iters, r.train_s);
      }
      rows[size_t(si)].push_back(std::move(r));
    };
    points[size_t(si)] = cv::run_schedule(sched, progress, step, snapshot);
    if (const nlhe::FullWidthTrainer* fw = cv::full_width_of(*tr)) {
      json& js = fw_info["seeds"].back();
      js["iterations"] = fw->iterations();
      js["train_s"] = train_s;
      js["preflop_s"] = fw->preflop_seconds();
      std::string line = "# fw seed " + std::to_string(seed) + ": " + std::to_string(fw->iterations()) +
                         " iterations in " + f6(train_s) + " s, preflop " + f6(fw->preflop_seconds()) + " s";
      if (const nlhe::TiedRootValues* p = fw->postflop()) {
        const nlhe::FwPostflopStats st = p->stats();
        line += "; postflop " + f6(st.seconds) + " s (build " + f6(st.build_s) + ", expand " + f6(st.expand_s) +
                ", traverse " + f6(st.traverse_s) + ", contract " + f6(st.contract_s) + ", apply " + f6(st.apply_s) +
                "), " + std::to_string(st.engine_builds) + " engine builds, " + std::to_string(st.flop_traversals) +
                " flop traversals, " + std::to_string(st.skipped) + " skipped; memory " +
                f6(double(fw->memory_bytes()) / 1e6) + " MB";
        js["postflop"] = {{"seconds", st.seconds},           {"build_s", st.build_s},
                          {"expand_s", st.expand_s},         {"traverse_s", st.traverse_s},
                          {"contract_s", st.contract_s},     {"apply_s", st.apply_s},
                          {"engine_builds", st.engine_builds}, {"flop_traversals", st.flop_traversals},
                          {"skipped", st.skipped},           {"table_bytes", p->table_bytes()},
                          {"memory_bytes", p->memory_bytes()}};
      }
      std::printf("%s\n", line.c_str());
    }
    if (points[size_t(si)].size() < sched.size()) {
      std::string skipped;
      size_t j = 0;
      for (int p = 0; p < int(sched.size()); ++p) {
        while (j < points[size_t(si)].size() && points[size_t(si)][j] < p) ++j;
        if (j == points[size_t(si)].size() || points[size_t(si)][j] != p) skipped += " " + std::to_string(p);
      }
      std::printf("# seed %llu: no snapshot at schedule points%s (one step crossed them; seed pairs skip them)\n",
                  (unsigned long long)seed, skipped.c_str());
    }
  }

  // Seed spread: every seed against the first at the same schedule point (equal budget: both snapshots taken with
  // the budget in [sched[point], sched[point + 1])).
  std::vector<json> pairs;
  if (a.seeds > 1) {
    cv::DistanceBasis pb = basis;
    if (!have_ref)  // the first seed's last as basis
      pb = cv::make_basis(tree, rows[0].back().profile, nullptr, dopt, pair_prob);
    for (int sj = 1; sj < a.seeds; ++sj) {
      for (const auto& [i, j] : cv::pair_by_point(points[0], points[size_t(sj)])) {
        const Row& x = rows[0][i];
        const Row& y = rows[size_t(sj)][j];
        if (x.point != y.point) throw std::logic_error("seed pair at different schedule points");
        const cv::StrategyDistance sd = cv::strategy_distance(tree, y.profile, x.profile, pb);
        const cv::EvDistance ed = cv::ev_distance(tree, y.profile, y.m.values, x.profile, x.m.values, pb, s.bb);
        std::ostringstream o;
        o << "pair," << a.label << "," << a.game << "," << a.trainer << "," << x.seed << "," << y.seed << "," << x.point
          << "," << f6(x.train_s) << "," << f6(y.train_s) << "," << f6(sd.l1) << "," << f6(sd.l1_edge) << ","
          << f6(sd.edge_share) << "," << f6(sd.worst_l1) << "," << f6(ed.mean_abs_mbb) << "," << f6(ed.max_abs_mbb)
          << "," << f6(ed.mean_se_mbb) << "," << f6(ed.node_mean_abs_mbb) << ",\"" << sd.worst << " | ev " << ed.worst
          << "\"";
        std::printf("%s\n", o.str().c_str());
        if (csv) csv << o.str() << "\n";
        pairs.push_back({{"seed_a", x.seed},
                         {"seed_b", y.seed},
                         {"point", x.point},
                         {"train_s", {x.train_s, y.train_s}},
                         {"l1", sd.l1},
                         {"l1_edge", sd.l1_edge},
                         {"edge_share", sd.edge_share},
                         {"worst_l1", sd.worst_l1},
                         {"worst", sd.worst},
                         {"ev_mean_mbb", ed.mean_abs_mbb},
                         {"ev_max_mbb", ed.max_abs_mbb},
                         {"ev_se_mbb", ed.mean_se_mbb},
                         {"node_ev_mbb", ed.node_mean_abs_mbb}});
      }
    }
  }
  if (s.fe)
    std::printf("# flop-set evaluator peak buffers %.0f MB; peak RSS %.0f MB\n", double(s.fe->peak_bytes()) / 1e6,
                peak_rss_mb());
  else
    std::printf("# peak RSS %.0f MB\n", peak_rss_mb());
  if (!a.json_out.empty()) {
    json j;
    j["label"] = a.label;
    j["game"] = a.game;
    j["key"] = s.key;
    j["trainer"] = a.trainer;
    j["reference"] = ref_info;
    j["flops"] = s.flops_desc;
    json rs = json::array();
    for (const auto& v : rows)
      for (const auto& r : v) rs.push_back(row_json(r));
    j["rows"] = rs;
    j["pairs"] = pairs;
    if (a.trainer == "fw") j["fw"] = fw_info;
    std::ofstream f(a.json_out);
    f << j.dump(1) << "\n";
  }
  // The gate: every seed's last snapshot.
  if (std::isfinite(a.max_nashconv_mbb)) {
    bool ok = true;
    for (const auto& v : rows) {
      const double nc = v.empty() ? kNaN : v.back().m.nc;
      const bool pass = std::isfinite(nc) && nc <= a.max_nashconv_mbb;
      std::printf("# gate: seed %d, %llu iterations: nashconv %s mbb %s %g\n", v.empty() ? -1 : v.back().seed,
                  v.empty() ? 0ULL : (unsigned long long)v.back().iters, f6(nc).c_str(), pass ? "<=" : "NOT <=",
                  a.max_nashconv_mbb);
      ok = ok && pass;
    }
    std::printf("# gate %s\n", ok ? "passed" : "FAILED");
    if (!ok) return 1;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(parse(argc, argv));
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc11c_converge: %s\n", e.what());
    return 2;
  }
}
