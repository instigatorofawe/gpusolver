// nlhe_mccfr and pushfold_exact behind gs::api (MC6): see preflop_backend.hpp.
#include "mccfr_engine/preflop_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "api/node_flags.hpp"
#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_categories.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/mccfr/store.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/pushfold/pfref.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/lbr.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/node_equity.hpp"
#include "mccfr_engine/preflop_locks.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "nav/navigator.hpp"
#include "session/uuid.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr_engine {

namespace {

using api::ActionKind;
using api::Capabilities;
using api::ChanceView;
using api::Code;
using api::LineResult;
using api::MetricVec;
using api::NavResult;
using api::NodeHeader;
using api::NodeQuery;
using api::NodeView;
using api::SaveMode;
using api::SaveResult;
using api::Status;
using nlohmann::json;
using session::BuildError;
using session::BuildRequest;
using session::PathResolution;
using session::SaveContext;
namespace stub = gs::api::stub;
using stub::McKind;
using stub::McNode;
using stub::McTree;
namespace nlhe = gs::mccfr::nlhe;
using pushfold::TerminalModel;

constexpr int K = 169;

uint32_t save_bit(SaveMode m) { return 1u << uint32_t(m); }

ThreadQos qos_for(api::Performance p) {
  switch (p) {
    case api::Performance::kBackground: return ThreadQos::kUtility;
    case api::Performance::kMax: return ThreadQos::kUserInteractive;
    default: return ThreadQos::kUserInitiated;
  }
}

const char* kMccfrOptionsSchema =
    R"J({"$schema":"https://json-schema.org/draft/2020-12/schema","title":"nlhe_mccfr engine options",)J"
    R"J("type":"object","additionalProperties":false,"properties":{)J"
    R"J("mode":{"enum":["hogwild","deterministic"],"description":"default: deterministic for trees without flop roots, else hogwild"},)J"
    R"J("seed":{"type":"integer","minimum":0,"default":1},"batch":{"type":"integer","minimum":1,"default":1024},)J"
    R"J("traversals_per_iteration":{"type":"integer","minimum":1,"default":16384},)J"
    R"J("discount":{"type":"object","additionalProperties":false,"properties":{"kind":{"enum":["linear","none"]},)J"
    R"J("epoch_iterations":{"type":"integer","minimum":1,"description":"a multiple of traversals_per_iteration; default 1 round without flop roots, else 64 rounds"},)J"
    R"J("until":{"type":["integer","null"],"minimum":0}}},)J"
    R"J("average":{"type":"object","additionalProperties":false,"properties":{"preflop":{"enum":["pass","swa"]},"postflop":{"enum":["swa","pass"]},)J"
    R"J("pass_every":{"type":"integer","minimum":0,"default":16,"description":"MCCFR iterations between average passes (mc4.md section 4); 0 = none"}}},)J"
    R"J("pruning":{"type":["object","boolean"]},"buckets":{"type":"object"},"abstraction":{"type":"object"},)J"
    R"J("precision":{"type":"object","properties":{"regret":{"enum":["f32"]},"average":{"enum":["f64"]}}},)J"
    R"J("terminal_model":{"enum":["true_game","independent_classes"],"default":"true_game"},)J"
    R"J("checkpoint_every_s":{"type":"number","minimum":0,"default":1800},)J"
    R"J("checkpoint_file":{"type":"string","description":"autosave target while running (a Full gs.sol/2 save); empty = no autosave"},)J"
    R"J("value_deals":{"type":"integer","minimum":1,"default":4194304,"description":"at most this many deals per sampled node-value query"},)J"
    R"J("value_se_bb":{"type":"number","minimum":0,"default":0.05,"description":"node values: sample until every shown value's standard error is below this (bb); 0 = use every deal"},)J"
    R"J("value_seconds":{"type":"number","minimum":0,"default":0.75,"description":"node values: time cap per query (s); 0 = none"},)J"
    R"J("metric_deals":{"type":"integer","minimum":1,"default":65536,"description":"deals per sampled ev_seat estimate (the standard errors are saved with it)"},)J"
    R"J("showdown":{"enum":["expected","dealt"],"default":"expected","description":"heads-up all-in showdowns and equity leaves: the exact expectation over boards (combo equity) or the dealt board"},)J"
    R"J("tables_dir":{"type":"string","description":"directory with the equity tables (default: the gs_equity cache)"}}})J";

const char* kPushfoldOptionsSchema =
    R"J({"$schema":"https://json-schema.org/draft/2020-12/schema","title":"pushfold_exact engine options",)J"
    R"J("type":"object","additionalProperties":false,"properties":{)J"
    R"J("algorithm":{"enum":["dcfr","cfr+"],"default":"dcfr"},"alpha":{"type":"number","default":1.5},)J"
    R"J("beta":{"type":"number","default":0},"gamma":{"type":"number","default":2},)J"
    R"J("terminal_model":{"enum":["true_game","independent_classes"],"default":"true_game"},)J"
    R"J("value_deals":{"type":"integer","minimum":1,"default":4194304},)J"
    R"J("value_se_bb":{"type":"number","minimum":0,"default":0.05},"value_seconds":{"type":"number","minimum":0,"default":0.75},)J"
    R"J("tables_dir":{"type":"string","description":"directory with the equity tables (default: the gs_equity cache)"}}})J";

void add_common_metrics(api::EngineInfo& e) {
  for (int s = 0; s < 10; ++s)
    e.metrics.push_back({"ev_seat" + std::to_string(s), "EV seat " + std::to_string(s), "mbb/hand", false});
}

// ---------------------------------------------------------------------------------------------------------
// Options

struct Options {
  bool pushfold = false;
  mccfr::TrainerOptions trainer;
  TerminalModel model = TerminalModel::kTrueGame;
  double checkpoint_every_s = 1800;
  std::string checkpoint_file;
  int64_t metric_deals = 1 << 16;
  // MC19: node values (nlhe_engine.hpp ValueOptions): at most value_deals deals, until every shown value's standard
  // error is under value_se_bb, within value_seconds.
  int64_t value_deals = int64_t(1) << 22;
  // value_seconds leaves room under 1 s for the rest of a query (MC19's target: a root query under 1 s).
  double value_se_bb = 0.05, value_seconds = 0.75;
  std::string tables_dir;
  bool expected_showdown = true;  // nlhe_game.hpp: heads-up showdowns in expectation
  std::string resume_file;
  pushfold::SolveOptions pf;
  json given = json::object();  // the options as given (provenance; a resume starts from them)
  // MC10: the postflop card abstraction (absent or an all-zero fingerprint: none chosen, flop roots stay
  // equity leaves) and the pruning threshold factor.
  std::string abs_fingerprint, abs_file_hint, abs_id;
  std::array<uint32_t, 3> buckets{1000, 1000, 1000};
  bool buckets_given = false;
  double prune_c = 1000;
  uint64_t prune_start_round = 100;
  bool prune_start_given = false;
};

bool zero_fingerprint(const std::string& fp) {
  const std::string hex = fp.rfind("sha256:", 0) == 0 ? fp.substr(7) : fp;
  return !hex.empty() && std::all_of(hex.begin(), hex.end(), [](char c) { return c == '0'; });
}
bool abstraction_chosen(const Options& o) { return !o.abs_fingerprint.empty() && !zero_fingerprint(o.abs_fingerprint); }

int64_t get_int(const json& o, const char* key, int64_t lo, const std::string& where) {
  const json& v = o.at(key);
  if (!v.is_number_integer() || v.get<int64_t>() < lo)
    throw std::invalid_argument("engine options: " + where + key + " must be an integer >= " + std::to_string(lo));
  return v.get<int64_t>();
}

void check_keys(const json& o, std::initializer_list<const char*> keys, const std::string& where) {
  for (auto it = o.begin(); it != o.end(); ++it) {
    bool ok = false;
    for (const char* k : keys) ok = ok || it.key() == k;
    if (!ok) throw std::invalid_argument("engine options: unknown member " + where + it.key());
  }
}

void parse_value_options(const json& j, Options& o) {
  if (j.contains("value_deals")) o.value_deals = get_int(j, "value_deals", 1, "");
  for (const char* k : {"value_se_bb", "value_seconds"})
    if (j.contains(k)) {
      if (!j[k].is_number() || !(j[k].get<double>() >= 0))
        throw std::invalid_argument(std::string("engine options: ") + k + " must be a number >= 0");
      (std::string(k) == "value_se_bb" ? o.value_se_bb : o.value_seconds) = j[k].get<double>();
    }
}

// set_open_value_options: the value options of files opened from now on (defaults unless a test set them).
std::mutex g_open_values_mu;
Options g_open_values;
Options open_value_options() {
  std::lock_guard lk(g_open_values_mu);
  return g_open_values;
}

Options parse_options(const std::string& text, bool pushfold_engine, bool has_flop_roots) {
  Options o;
  o.pushfold = pushfold_engine;
  json j = json::object();
  if (!text.empty()) {
    j = json::parse(text, nullptr, false);
    if (!j.is_object()) throw std::invalid_argument("engine options are not a JSON object (engine_json)");
  }
  if (j.contains("_resume_file")) {
    o.resume_file = j["_resume_file"].get<std::string>();
    j.erase("_resume_file");
  }
  o.given = j;
  auto model = [&](const json& v) {
    if (!v.is_string() || !pushfold::parse_terminal_model(v.get<std::string>(), o.model))
      throw std::invalid_argument("engine options: terminal_model must be true_game or independent_classes");
  };
  if (pushfold_engine) {
    check_keys(j, {"algorithm", "alpha", "beta", "gamma", "terminal_model", "value_deals", "value_se_bb", "value_seconds",
                   "tables_dir"},
               "");
    if (j.contains("algorithm")) {
      const std::string a = j["algorithm"].is_string() ? j["algorithm"].get<std::string>() : "";
      if (a == "dcfr") o.pf.algorithm = pushfold::Algorithm::kDcfr;
      else if (a == "cfr+") o.pf.algorithm = pushfold::Algorithm::kCfrPlus;
      else throw std::invalid_argument("engine options: algorithm must be dcfr or cfr+");
    }
    for (const char* k : {"alpha", "beta", "gamma"})
      if (j.contains(k)) {
        if (!j[k].is_number()) throw std::invalid_argument(std::string("engine options: ") + k + " must be a number");
        (k[0] == 'a' ? o.pf.alpha : k[0] == 'b' ? o.pf.beta : o.pf.gamma) = j[k].get<double>();
      }
    if (j.contains("terminal_model")) model(j["terminal_model"]);
    parse_value_options(j, o);
    if (j.contains("tables_dir")) o.tables_dir = j["tables_dir"].get<std::string>();
    return o;
  }
  check_keys(j,
             {"mode", "seed", "batch", "traversals_per_iteration", "discount", "average", "pruning", "buckets",
              "abstraction", "precision", "terminal_model", "checkpoint_every_s", "checkpoint_file", "value_deals",
              "value_se_bb", "value_seconds", "metric_deals", "tables_dir", "showdown"},
             "");
  mccfr::TrainerOptions& t = o.trainer;
  t = nlhe::default_options(has_flop_roots);
  if (j.contains("mode")) {
    const std::string m = j["mode"].is_string() ? j["mode"].get<std::string>() : "";
    if (m == "hogwild") t.mode = mccfr::Mode::kHogwild;
    else if (m == "deterministic") t.mode = mccfr::Mode::kDeterministic;
    else throw std::invalid_argument("engine options: mode must be hogwild or deterministic");
  }
  if (j.contains("seed")) t.seed = uint64_t(get_int(j, "seed", 0, ""));
  if (j.contains("batch")) t.batch = uint32_t(get_int(j, "batch", 1, ""));
  bool epoch_given = false;
  if (j.contains("traversals_per_iteration")) t.iterations_per_round = uint64_t(get_int(j, "traversals_per_iteration", 1, ""));
  if (j.contains("discount")) {
    const json& d = j["discount"];
    if (!d.is_object()) throw std::invalid_argument("engine options: discount must be an object");
    check_keys(d, {"kind", "epoch_iterations", "until"}, "discount.");
    const std::string kind = d.value("kind", "linear");
    if (kind != "linear" && kind != "none") throw std::invalid_argument("engine options: discount.kind must be linear or none");
    if (d.contains("epoch_iterations")) {
      t.epoch_iterations = uint64_t(get_int(d, "epoch_iterations", 1, "discount."));
      epoch_given = true;
    }
    if (kind == "none") {
      t.epoch_iterations = 0;
      epoch_given = true;
    }
    if (d.contains("until") && !d["until"].is_null()) t.discount_until = uint64_t(get_int(d, "until", 0, "discount."));
  }
  if (!epoch_given)  // the default epoch is a number of rounds (mccfr.md §6)
    t.epoch_iterations = (has_flop_roots ? 64 : 1) * t.iterations_per_round;
  if (j.contains("average")) {
    const json& a = j["average"];
    if (!a.is_object()) throw std::invalid_argument("engine options: average must be an object");
    check_keys(a, {"preflop", "postflop", "pass_every"}, "average.");
    const std::string pre = a.value("preflop", "pass");
    if (pre == "swa") t.average = mccfr::AveragePolicy::kAllSwa;
    else if (pre != "pass") throw std::invalid_argument("engine options: average.preflop must be pass or swa");
    if (a.contains("pass_every")) t.pass_every = uint64_t(get_int(a, "pass_every", 0, "average."));
  }
  if (j.contains("pruning")) {  // preflop_scope.md §3.4 (MC10): postflop decisions before the river only
    const json& p = j["pruning"];
    if (p.is_boolean()) {
      t.pruning.enabled = p.get<bool>();
    } else if (p.is_object()) {
      check_keys(p, {"enabled", "start_round", "start_iteration", "probability", "c"}, "pruning.");
      t.pruning.enabled = p.value("enabled", true);
      if (p.contains("start_round")) {
        o.prune_start_round = uint64_t(get_int(p, "start_round", 0, "pruning."));
        o.prune_start_given = true;
      }
      if (p.contains("start_iteration")) {
        t.pruning.start_iteration = uint64_t(get_int(p, "start_iteration", 0, "pruning."));
        o.prune_start_given = false;
        o.prune_start_round = UINT64_MAX;  // explicit iteration
      }
      if (p.contains("probability")) {
        if (!p["probability"].is_number()) throw std::invalid_argument("engine options: pruning.probability must be a number");
        t.pruning.probability = p["probability"].get<double>();
      }
      if (p.contains("c")) {
        if (!p["c"].is_number() || !(p["c"].get<double>() > 0))
          throw std::invalid_argument("engine options: pruning.c must be a positive number");
        o.prune_c = p["c"].get<double>();
      }
    } else {
      throw std::invalid_argument("engine options: pruning must be true, false or an object");
    }
  }
  if (j.contains("buckets")) {
    const json& b = j["buckets"];
    if (!b.is_object()) throw std::invalid_argument("engine options: buckets must be an object {flop, turn, river}");
    check_keys(b, {"flop", "turn", "river"}, "buckets.");
    const char* names[3] = {"flop", "turn", "river"};
    for (int s = 0; s < 3; ++s)
      if (b.contains(names[s])) {
        const int64_t v = get_int(b, names[s], 1, "buckets.");
        if (v > 65535) throw std::invalid_argument(std::string("engine options: buckets.") + names[s] + " must be at most 65535");
        o.buckets[size_t(s)] = uint32_t(v);
      }
    o.buckets_given = true;
  }
  if (j.contains("abstraction")) {
    const json& a = j["abstraction"];
    if (!a.is_object()) throw std::invalid_argument("engine options: abstraction must be an object {fingerprint, file_hint}");
    check_keys(a, {"id", "fingerprint", "file_hint"}, "abstraction.");
    for (const char* k : {"id", "fingerprint", "file_hint"})
      if (a.contains(k) && !a[k].is_null() && !a[k].is_string())
        throw std::invalid_argument(std::string("engine options: abstraction.") + k + " must be a string");
    if (a.contains("fingerprint") && a["fingerprint"].is_string()) o.abs_fingerprint = a["fingerprint"].get<std::string>();
    if (a.contains("file_hint") && a["file_hint"].is_string()) o.abs_file_hint = a["file_hint"].get<std::string>();
    if (a.contains("id") && a["id"].is_string()) o.abs_id = a["id"].get<std::string>();
    std::array<uint32_t, 3> syn{};
    if (nlhe::Bucketing::parse_synthetic(o.abs_fingerprint, syn)) {
      if (o.buckets_given && syn != o.buckets)
        throw std::invalid_argument("engine options: buckets differ from the synthetic abstraction's");
      o.buckets = syn;
    }
  }
  if (o.prune_start_round != UINT64_MAX) t.pruning.start_iteration = o.prune_start_round * t.iterations_per_round;
  if (j.contains("precision")) {
    const json& p = j["precision"];
    if (p.is_object() && p.value("average", "f64") != "f64")
      throw std::invalid_argument("engine options: precision.average f32 is not implemented (f64 averages)");
    if (p.is_object() && p.value("regret", "f32") != "f32")
      throw std::invalid_argument("engine options: precision.regret must be f32");
  }
  if (j.contains("terminal_model")) model(j["terminal_model"]);
  if (j.contains("checkpoint_every_s")) {
    if (!j["checkpoint_every_s"].is_number() || j["checkpoint_every_s"].get<double>() < 0)
      throw std::invalid_argument("engine options: checkpoint_every_s must be a number >= 0");
    o.checkpoint_every_s = j["checkpoint_every_s"].get<double>();
  }
  if (j.contains("checkpoint_file")) o.checkpoint_file = j["checkpoint_file"].get<std::string>();
  parse_value_options(j, o);
  if (j.contains("metric_deals")) o.metric_deals = get_int(j, "metric_deals", 1, "");
  if (j.contains("tables_dir")) o.tables_dir = j["tables_dir"].get<std::string>();
  if (j.contains("showdown")) {
    const std::string v = j["showdown"].is_string() ? j["showdown"].get<std::string>() : "";
    if (v != "expected" && v != "dealt") throw std::invalid_argument("engine options: showdown must be expected or dealt");
    o.expected_showdown = v == "expected";
  }
  t.validate();
  return o;
}

// `prune_c` is the game's pruning threshold factor (C_I = -c (pot + stack)): not a trainer option, but part of
// the checkpoint all the same (continuing needs the same pruning, mc10.md §3).
json state_to_json(const mccfr::TrainerState& s, double prune_c) {
  const auto& o = s.options;
  return {{"regret", "f32"},
          {"average", "f64"},
          {"t", s.iteration},
          {"round", o.iterations_per_round ? s.iteration / o.iterations_per_round : 0},
          {"epoch", o.epoch_iterations ? s.iteration / o.epoch_iterations : 0},
          {"mode", mccfr::mode_name(o.mode)},
          {"seed", o.seed},
          {"batch", o.batch},
          {"traversals_per_iteration", o.iterations_per_round},
          {"epoch_iterations", o.epoch_iterations},
          {"discount_until", o.discount_until},
          {"pass_every", o.pass_every},
          {"average_policy", o.average == mccfr::AveragePolicy::kAllSwa    ? "swa"
                             : o.average == mccfr::AveragePolicy::kAllPass ? "pass_all"
                                                                           : "per_node"},
          {"pruning", {{"enabled", o.pruning.enabled},
                       {"start_iteration", o.pruning.start_iteration},
                       {"probability", o.pruning.probability},
                       {"c", prune_c}}}};
}

mccfr::TrainerState state_from_json(const json& j) {
  mccfr::TrainerState s;
  auto& o = s.options;
  s.iteration = j.at("t").get<uint64_t>();
  const std::string m = j.at("mode").get<std::string>();
  o.mode = m == "deterministic" ? mccfr::Mode::kDeterministic : mccfr::Mode::kHogwild;
  o.seed = j.at("seed").get<uint64_t>();
  o.batch = j.at("batch").get<uint32_t>();
  o.iterations_per_round = j.at("traversals_per_iteration").get<uint64_t>();
  o.epoch_iterations = j.at("epoch_iterations").get<uint64_t>();
  o.discount_until = j.at("discount_until").get<uint64_t>();
  o.pass_every = j.at("pass_every").get<uint64_t>();
  const std::string a = j.at("average_policy").get<std::string>();
  o.average = a == "swa" ? mccfr::AveragePolicy::kAllSwa : a == "pass_all" ? mccfr::AveragePolicy::kAllPass
                                                                          : mccfr::AveragePolicy::kPerNode;
  if (j.contains("pruning")) {  // MC10; older files never pruned
    const json& p = j["pruning"];
    o.pruning.enabled = p.at("enabled").get<bool>();
    o.pruning.start_iteration = p.at("start_iteration").get<uint64_t>();
    o.pruning.probability = p.at("probability").get<double>();
  }
  return s;
}

// ---------------------------------------------------------------------------------------------------------
// The spot

struct Spot {
  std::string normalized, key, rules_fp;
  std::unique_ptr<McTree> view;
  std::unique_ptr<rules::PreflopTree> tree;
  nlhe::GameSettings settings;  // rake and ranges
  bool full_ranges = true;
  int64_t postflop_roots = 0;  // flop roots that match a tree.postflop entry (MC10)
};

Spot load_spot(const std::string& text) {
  const spot::CheckResult r = spot::check_preflop(text);
  if (const api::Diagnostic* e = r.first_error()) {
    if (r.legacy) throw BuildError(Code::kFormat, spot::kLegacySpotMessage);
    throw std::invalid_argument((e->pointer.empty() ? std::string("/") : e->pointer) + ": " + e->message);
  }
  Spot s;
  s.normalized = r.normalized_json;
  s.key = r.spot_key;
  s.rules_fp = rules_fingerprint(s.normalized);
  s.view = std::make_unique<McTree>(stub::parse_mc_spot(s.normalized));
  rules::CompileResult cr = rules::compile_json(s.normalized);
  if (!cr.ok) throw std::invalid_argument("/tree: the preflop tree does not compile");
  s.tree = std::make_unique<rules::PreflopTree>(std::move(cr.tree));
  for (int32_t id = 0; id < int32_t(s.tree->size()); ++id)
    if (s.tree->node(id).kind == rules::NodeKind::kFlopRoot && s.tree->node(id).postflop >= 0) ++s.postflop_roots;
  const json n = json::parse(s.normalized);
  const json& rk = n["game"]["rake"];
  s.settings.rake.rate = rk.value("pct", 0.0) / 100.0;
  s.settings.rake.cap = rk.contains("cap") ? rk["cap"].get<double>() : std::numeric_limits<double>::infinity();
  s.settings.rake.no_flop_no_drop = rk.value("no_flop_no_drop", true);
  if (rk.contains("cap_tiers")) throw std::invalid_argument("/game/rake/cap_tiers: reserved, not supported yet");
  for (const json& seat : n["seats"]) s.full_ranges = s.full_ranges && !seat.contains("range");
  if (!s.full_ranges) {
    for (const auto& w : s.view->spot().weights) s.settings.weights.push_back(w);
  }
  return s;
}

std::shared_ptr<const pushfold::ClassTables> load_tables(int seats, TerminalModel model, const std::string& dir,
                                                       const session::SolveBackend::LogFn& log) {
  if (!dir.empty())
    return std::make_shared<pushfold::ClassTables>(pushfold::load_equity_tables_from_dir(seats, model, dir));
  equity::EnsureOptions eo;
  eo.generate = true;             // heads-up tables: seconds, generated on first use
  eo.generate_threeway = false;   // three-way and E2: only `gs_equity_tables generate` (mc2t.md §9)
  eo.log = [&](const std::string& m) {
    if (log) log("Equity tables: " + m);
  };
  return std::make_shared<pushfold::ClassTables>(pushfold::load_equity_tables(seats, model, eo));
}

// An abstraction file_hint that does not resolve from the working directory: the file of that name next to the
// solution file, if there is one (else the hint unchanged: the cache and GPUSOLVER_ABS_DIR are tried next).
std::string hint_near(const std::string& hint, const std::string& solution_path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (hint.empty() || solution_path.empty() || fs::exists(hint, ec)) return hint;
  const fs::path p = fs::path(solution_path).parent_path() / fs::path(hint).filename();
  return fs::is_regular_file(p, ec) ? p.string() : hint;
}

// The exact heads-up combo equities (nlhe_game.hpp: heads-up showdowns in expectation). Null when they are not
// at hand (logged); `generate` follows the heads-up rule (seconds, on first use).
std::shared_ptr<const equity::HuComboTable> load_hu_combo(const std::string& dir, bool generate,
                                                          const session::SolveBackend::LogFn& log) {
  try {
    if (!dir.empty())
      return std::make_shared<equity::HuComboTable>(
          equity::read_hu_combo(std::filesystem::path(dir) / equity::table_file_name(equity::TableKind::kHuCombo)));
    equity::EnsureOptions eo;
    eo.generate = generate;
    eo.log = [&](const std::string& m) {
      if (log) log("Equity tables: " + m);
    };
    return std::make_shared<equity::HuComboTable>(equity::read_hu_combo(equity::ensure_table(equity::TableKind::kHuCombo, eo)));
  } catch (const std::exception& e) {
    if (log) log(std::string("heads-up showdowns on the dealt board (no combo equity table): ") + e.what());
    return nullptr;
  }
}

// MC8: the class-level equities of a tree's EQR leaves (nlhe_game.hpp), null if it has none. From `dir` when given,
// else the gs_equity cache, where the heads-up class table follows `generate` (a build generates it on first use,
// seconds; an open does not); the three-way table, needed only when a leaf splits a pot between three seats, is
// never generated here (mc2t.md §9: `gs_equity_tables generate --tables threeway`): a missing one throws, naming
// the command.
std::shared_ptr<const nlhe::LeafEquity> load_leaf_equity(const rules::PreflopTree& tree, const nlhe::Blueprint* bp,
                                                         const std::string& dir,
                                                         const session::SolveBackend::LogFn& log, bool generate) {
  const nlhe::EqrNeeds need = nlhe::eqr_needs(tree, bp);
  if (!need.leaves) return nullptr;
  namespace fs = std::filesystem;
  auto path = [&](equity::TableKind k) {
    if (!dir.empty()) {
      const fs::path p = fs::path(dir) / equity::table_file_name(k);
      std::error_code ec;
      if (k == equity::TableKind::kThreeway && !fs::exists(p, ec))
        throw std::runtime_error(equity::threeway_missing_message(p));
      return p;
    }
    equity::EnsureOptions eo;
    eo.generate = generate;  // heads-up tables only: generate_threeway stays false
    eo.log = [&](const std::string& m) {
      if (log) log("Equity tables: " + m);
    };
    return equity::ensure_table(k, eo);
  };
  const equity::HuClassTable hu = equity::read_hu_class(path(equity::TableKind::kHuClass));
  std::shared_ptr<const equity::ThreewayTable> three;
  if (need.three_way)
    three = std::make_shared<const equity::ThreewayTable>(equity::read_threeway(path(equity::TableKind::kThreeway)));
  if (log)
    log(std::string("EQR leaves: class equities (heads-up") + (three ? ", three-way" : "") + ")");
  return nlhe::make_leaf_equity(hu, std::move(three));
}

// ---------------------------------------------------------------------------------------------------------
// MC12a: the LBR evaluator's copy of a solution

// Every postflop decision's rows (each bucket, f32), copied from a policy so that an LBR evaluation runs off the
// backend's thread while a live job trains on.
class RowsPolicy final : public nlhe::PostflopPolicy {
 public:
  RowsPolicy(const nlhe::PreflopGame& g, const nlhe::PostflopPolicy& src) : n_pre_(g.preflop_nodes()) {
    const mccfr::PublicTree& pt = g.tree();
    first_.assign(pt.size() - n_pre_, 0);
    k_.assign(pt.size() - n_pre_, 0);
    size_t total = 0;
    for (uint32_t i = n_pre_; i < pt.size(); ++i)
      if (pt.node(i).kind == mccfr::NodeKind::kDecision) total += size_t(pt.node(i).num_classes) * pt.node(i).num_children;
    rows_.reserve(total);
    std::vector<double> row(mccfr::kMaxActions);
    for (uint32_t i = n_pre_; i < pt.size(); ++i) {
      const mccfr::PublicNode& n = pt.node(i);
      if (n.kind != mccfr::NodeKind::kDecision) continue;
      first_[i - n_pre_] = rows_.size();
      k_[i - n_pre_] = uint8_t(n.num_children);
      for (uint32_t b = 0; b < n.num_classes; ++b) {
        src.row(i, b, row.data());
        for (uint32_t a = 0; a < n.num_children; ++a) rows_.push_back(float(row[a]));
      }
    }
  }
  void row(uint32_t node, uint32_t bucket, double* out) const override {
    const size_t i = node - n_pre_;
    const float* p = rows_.data() + first_[i] + size_t(bucket) * k_[i];
    for (int a = 0; a < k_[i]; ++a) out[a] = double(p[a]);
  }

 private:
  uint32_t n_pre_ = 0;
  std::vector<size_t> first_;
  std::vector<uint8_t> k_;
  std::vector<float> rows_;
};

// Everything an LBR evaluation needs, owned (the backend may be rebuilt or closed while it runs).
struct LbrSnapshot {
  std::shared_ptr<const rules::PreflopTree> tree;
  nlhe::GameSettings settings;  // its raw pointers point into the holders below
  std::shared_ptr<const pushfold::ClassTables> tables;
  std::shared_ptr<const equity::HuComboTable> hu_combo;
  std::vector<double> profile;
  std::unique_ptr<RowsPolicy> post;
  int32_t root = -1;  // a subgame's flop root (preflop node id) and its flop
  std::array<Card, 3> flop{};
  json source;  // the report's "source"
};

api::LbrReport run_lbr(const LbrSnapshot& s, const api::LbrQuery& q) {
  api::LbrReport out;
  nlhe::LbrOptions o;
  o.deals = q.deals;
  o.seed = q.seed;
  o.max_seconds = q.max_seconds;
  o.extra_bets = q.extra_sizes;
  o.root = s.root;
  o.flop = s.flop;
  if (q.preflop == "lbr") o.preflop = nlhe::LbrPreflop::kLbr;
  else if (q.preflop != "call") throw std::invalid_argument("lbr: preflop is \"call\" or \"lbr\"");
  if (q.equity == "calling_range") o.equity = nlhe::LbrEquity::kCallingRange;
  else if (q.equity != "range") throw std::invalid_argument("lbr: equity is \"range\" or \"calling_range\"");
  std::unique_ptr<equity::HuClassTable> table;
  if (o.preflop == nlhe::LbrPreflop::kLbr && s.root < 0) {
    try {
      const std::filesystem::path f =
          q.tables_dir.empty() ? equity::ensure_table(equity::TableKind::kHuClass)
                               : std::filesystem::path(q.tables_dir) / equity::table_file_name(equity::TableKind::kHuClass);
      table = std::make_unique<equity::HuClassTable>(equity::read_hu_class(f));
    } catch (const std::exception& e) {
      out.status = {Code::kUnsupported, std::string("lbr: preflop \"lbr\" needs the heads-up class table: ") + e.what(), ""};
      return out;
    }
    o.preflop_table = table.get();
  }
  const nlhe::PreflopGame game(*s.tree, s.settings);
  ThreadPool pool(ThreadPoolOptions{q.threads > 0 ? q.threads : 0, 0, ThreadQos::kUserInitiated});
  const nlhe::LbrResult r = nlhe::local_best_response(game, nlhe::Policy{s.profile, s.post.get()}, o, &pool);
  const double mbb = 1000.0 / r.bb;
  json rep;
  rep["schema"] = "gs.lbr/1";
  rep["source"] = s.source;
  rep["query"] = {{"deals", q.deals},          {"seed", q.seed},     {"threads", pool.num_threads()},
                  {"max_seconds", q.max_seconds}, {"extra_sizes", q.extra_sizes}, {"preflop", q.preflop},
                  {"equity", q.equity},        {"path", q.path}};
  rep["units"] = {{"mbb", "thousandths of a big blind per hand"},
                  {"values", s.root >= 0 ? "the responder's winnings relative to half the root's pot (the exact "
                                           "engine's convention)"
                                         : "the responder's net winnings per hand"}};
  json seats = json::array();
  for (int p = 0; p < 2; ++p)
    seats.push_back({{"seat", s.source["seats"].is_array() && s.source["seats"].size() == 2 ? s.source["seats"][size_t(p)]
                                                                                          : json(p)},
                     {"value_mbb", r.value[size_t(p)] * mbb},
                     {"se_mbb", r.se[size_t(p)] * mbb}});
  rep["seats"] = seats;
  rep["lbr_mbb"] = r.lbr * mbb;
  rep["se_mbb"] = r.lbr_se * mbb;
  rep["deals"] = r.deals;
  rep["seconds"] = r.seconds;
  rep["deals_per_s"] = r.seconds > 0 ? double(r.deals) / r.seconds : 0.0;
  rep["timed_out"] = r.timed_out;
  const bool raked = s.settings.rake.raked();
  rep["raked"] = raked;
  rep["note"] = raked ? "with rake the game is not zero-sum: lbr_mbb is the responder's mean winnings, not a bound on "
                        "the exploitability"
                      : "lbr_mbb <= the exploitability (NashConv / 2) up to its standard error";
  json acts = json::object();
  const char* streets[4] = {"preflop", "flop", "turn", "river"};
  for (int st = 0; st < 4; ++st)
    acts[streets[st]] = {{"fold", r.actions[size_t(st)][0]},
                         {"check_call", r.actions[size_t(st)][1]},
                         {"bet_raise", r.actions[size_t(st)][2]}};
  rep["responder_actions"] = acts;
  rep["unmapped_decisions"] = r.unmapped;
  rep["unmapped_fallback"] = "check_call";
  rep["unmapped_actions"] = {{"fold", r.unmapped_actions[0]},
                             {"check_call", r.unmapped_actions[1]},
                             {"bet_raise", r.unmapped_actions[2]}};
  rep["unmapped_runs"] = r.unmapped_runs;
  rep["unmapped_value_mbb"] = r.unmapped_value * mbb;
  rep["rich_nodes"] = {r.rich_nodes[0], r.rich_nodes[1]};
  rep["warnings"] = r.warnings;
  out.report_json = rep.dump();
  out.lbr_mbb = r.lbr * mbb;
  out.se_mbb = r.lbr_se * mbb;
  out.deals = r.deals;
  out.seconds = r.seconds;
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// The backend

enum class Kind { kMccfr, kPushfold, kLoaded };

class PreflopBackend final : public session::SolveBackend {
 public:
  explicit PreflopBackend(Kind k) : kind_(k) {}

  // ---- Build
  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    if (kind_ == Kind::kLoaded) throw std::logic_error("a loaded solution is not built");
    set_phase("tree");
    spot_ = load_spot(req.spot_json);
    const rules::PreflopTree& t = *spot_.tree;
    const auto& c = t.counts();
    const bool flop = c.flop_roots > 0;
    std::string opts_text = req.options.engine_json;
    // Continuing a Full save: the file's options, then any given here (the trainer refuses a change).
    std::unique_ptr<PreflopFile> resume;
    {
      json j = opts_text.empty() ? json::object() : json::parse(opts_text, nullptr, false);
      if (j.is_object() && j.contains("_resume_file")) {
        const std::string file = j["_resume_file"].get<std::string>();
        try {
          resume = std::make_unique<PreflopFile>(read_preflop_header(file));
        } catch (const solfile::FormatError& e) {
          throw BuildError(Code::kFormat, e.what());
        } catch (const std::exception& e) {
          throw BuildError(Code::kIo, e.what());
        }
        if (resume->engine != engine_id())
          throw BuildError(Code::kUnsupported, "this file was solved by " + resume->engine + ", not " + engine_id());
        if (resume->save_mode != "full")
          throw BuildError(Code::kUnsupported, "only Full saves can continue solving (this file is " + resume->save_mode + ")");
        if (resume->rules_fingerprint != spot_.rules_fp)
          throw BuildError(Code::kUnsupported, "the file's rules fingerprint differs from its spot's");
        json base = json::object();
        const json prov = json::parse(resume->provenance_json, nullptr, false);
        if (prov.is_object() && prov.contains("options") && prov["options"].is_object()) base = prov["options"];
        for (auto it = j.begin(); it != j.end(); ++it) base[it.key()] = it.value();
        opts_text = base.dump();
      }
    }
    opts_ = parse_options(opts_text, kind_ == Kind::kPushfold, flop);
    if (kind_ == Kind::kMccfr && spot_.postflop_roots > 0) {
      if (!abstraction_chosen(opts_)) {
        log(std::to_string(spot_.postflop_roots) +
            " flop roots have a postflop tree, but no card abstraction is chosen (engine option "
            "abstraction.fingerprint): they are " +
            rules::leaf_kind_name(t.spot().leaf.kind) + " leaves");
      } else {
        setup_blueprint(log, resume ? resume->info.path : std::string());
        if (resume && resume->blueprint && resume->abstraction_fingerprint != bk_->fingerprint())
          throw BuildError(Code::kUnsupported, "continuing needs the same abstraction: the file has " +
                                                   resume->abstraction_fingerprint + ", these options give " +
                                                   bk_->fingerprint());
      }
    }
    if (resume && resume->blueprint != bool(bk_))
      throw BuildError(Code::kUnsupported, resume->blueprint ? "continuing a blueprint needs its abstraction (engine option abstraction)"
                                                             : "this file has no postflop: continue it without an abstraction");
    char buf[320];
    std::snprintf(buf, sizeof buf,
                  "Building tree... %d seats: %lld decision nodes, %lld actions, %lld fold / %lld all-in terminals, "
                  "%lld flop roots (%s leaves)",
                  t.seats(), (long long)c.decisions, (long long)c.actions, (long long)c.fold_terminals,
                  (long long)c.allin_terminals, (long long)c.flop_roots, rules::leaf_kind_name(t.spot().leaf.kind));
    log(buf);
    try {
      leaf_ = load_leaf_equity(t, bp_.get(), opts_.tables_dir, log, true);
    } catch (const std::exception& e) {
      throw BuildError(Code::kUnsupported, std::string("leaf_model eqr: ") + e.what());
    }
    const int threads = req.options.threads > 0 ? req.options.threads : default_thread_count();
    perf_ = req.options.perf;
    set_phase("allocating");
    // The exact evaluator: push/fold (no flop root), 2-3 seats, full ranges, no rake; MC8: heads-up also with
    // flop roots that are leaves (no blueprint postflop).
    const bool exact_game = (!flop || (t.seats() == 2 && !bp_)) && t.seats() <= pushfold::kMaxExactSeats &&
                            spot_.full_ranges && !spot_.settings.rake.raked();
    if (t.seats() == 2 && opts_.model == TerminalModel::kTrueGame && opts_.expected_showdown)
      hu_combo_ = load_hu_combo(opts_.tables_dir, true, log);
    if (kind_ == Kind::kPushfold) {
      if (!exact_game)
        throw std::invalid_argument(
            "pushfold_exact solves 2-3 seat trees without flop roots (heads-up: flop roots as leaves), full ranges "
            "and no rake exactly");
      // Its heads-up flop roots are leaves: a spot that gives them postflop trees is another game (review fix:
      // refused, as before MC8, rather than solved with the trees silently dropped).
      if (spot_.postflop_roots > 0)
        throw std::invalid_argument("pushfold_exact values flop roots as " +
                                    std::string(rules::leaf_kind_name(t.spot().leaf.kind)) + " leaves, but " +
                                    std::to_string(spot_.postflop_roots) +
                                    " flop roots have a tree.postflop tree: solve them with nlhe_mccfr and a card "
                                    "abstraction, or remove the postflop entries");
      try {
        tables_ = load_tables(t.seats(), opts_.model, opts_.tables_dir, log);
      } catch (const std::exception& e) {
        throw BuildError(Code::kUnsupported, std::string("pushfold_exact: ") + e.what());
      }
      pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{threads, 0, qos_for(perf_)});
      cg_ = std::make_unique<pushfold::ClassGame>(t, *tables_, opts_.model);
      opts_.pf.pool = pool_.get();
      pf_ = std::make_unique<pushfold::Solver>(*cg_, opts_.pf);
      value_game_ = std::make_unique<nlhe::PreflopGame>(t, game_settings());
      memory_ = uint64_t(cg_->profile_size()) * 8 * 3 + tables_bytes();
      std::snprintf(buf, sizeof buf, "pushfold_exact: %s, %s, %s", pushfold::algorithm_name(opts_.pf.algorithm),
                    pushfold::terminal_model_name(opts_.model), tables_->provenance.c_str());
      log(buf);
    } else {
      if (opts_.model == TerminalModel::kIndependentClasses) {
        if (t.seats() > 3) throw std::invalid_argument("engine options: independent_classes needs 2 or 3 seats");
        try {
          tables_ = load_tables(t.seats(), opts_.model, opts_.tables_dir, log);
        } catch (const std::exception& e) {
          throw BuildError(Code::kUnsupported, std::string("terminal_model independent_classes: ") + e.what());
        }
      } else if (exact_game) {
        try {  // for the exact nashconv_mbb metric only: a missing table costs the metric, not the build
          tables_ = load_tables(t.seats(), opts_.model, opts_.tables_dir, log);
        } catch (const std::exception& e) {
          log(std::string("nashconv_mbb unavailable: ") + e.what());
        }
      }
      engine_ = std::make_unique<nlhe::Engine>(rules::PreflopTree(t), game_settings(), tables_, opts_.trainer, threads,
                                               qos_for(perf_));
      if (tables_ && exact_game) cg_ = std::make_unique<pushfold::ClassGame>(engine_->tree(), *tables_, opts_.model);
      memory_ = engine_->store_bytes() + tables_bytes() + (bk_ ? bk_->table_bytes() : 0);
      const auto& o = opts_.trainer;
      std::snprintf(buf, sizeof buf,
                    "nlhe_mccfr: %s, seed %llu, T %llu, batch %u, epoch %llu, pass every %llu, %s, store %.2f MB, "
                    "SWA multiparty nodes %llu",
                    mccfr::mode_name(o.mode), (unsigned long long)o.seed, (unsigned long long)o.iterations_per_round,
                    o.batch, (unsigned long long)o.epoch_iterations, (unsigned long long)o.pass_every,
                    pushfold::terminal_model_name(opts_.model), double(engine_->store_bytes()) / 1e6,
                    (unsigned long long)engine_->swa_multiparty_nodes());
      log(buf);
      if (resume) {
        // The same game (gsol_format.md §8.5): the terminal model and the showdown rule the regrets and
        // averages were accumulated under. (The trainer refuses a change of a scheduling option.)
        const json prov = json::parse(resume->provenance_json, nullptr, false);
        const json now = base_provenance();
        for (const char* key : {"terminal_model", "showdown"}) {
          const std::string was = prov.is_object() && prov.contains(key) && prov[key].is_string()
                                      ? prov[key].get<std::string>()
                                      : std::string(key == std::string("terminal_model") ? "true_game" : "");
          if (!was.empty() && was != now[key].get<std::string>())
            throw BuildError(Code::kUnsupported, std::string("continuing needs the same ") + key +
                                                     ": the file has " + was + ", these options give " +
                                                     now[key].get<std::string>());
        }
        try {
          std::vector<float> r;
          std::vector<double> a;
          if (resume->blueprint) {
            verify_blueprint_tree(*resume, engine_->game());
            read_state(*resume, engine_->game().tree(), r, a);
          } else {
            verify_tree(*resume, engine_->tree());
            read_state(*resume, engine_->tree(), r, a);
          }
          const json st = json::parse(resume->state_json);
          const mccfr::TrainerState ts = state_from_json(st);
          // The threshold factor lives in the game, not in the trainer's options: compared here (a file without
          // it was saved with the default).
          if ((ts.options.pruning.enabled || opts_.trainer.pruning.enabled) && st.contains("pruning") &&
              st["pruning"].value("c", 1000.0) != opts_.prune_c)
            throw std::invalid_argument("mccfr: checkpoint option differs: pruning.c");
          engine_->restore(ts, r, a);
        } catch (const solfile::FormatError& e) {
          throw BuildError(Code::kFormat, e.what());
        } catch (const std::invalid_argument& e) {
          throw BuildError(Code::kUnsupported, e.what());
        }
        parent_id_ = json::parse(resume->info.header_text).value("solution_id", "");
        // MC18: the file's locks (gs.sol `locks` section) hold again, so the continued job is the one that went on.
        if (!resume->locks_json.empty()) {
          const api::LockResult lr = set_locks(resume->locks_json, true);
          if (!lr.applied)
            throw BuildError(Code::kFormat, "gs.sol: the file's locks do not apply: " + lr.status.message);
          std::snprintf(buf, sizeof buf, "Locks restored: %lld row(s) on %lld node(s)", (long long)lr.rows,
                        (long long)lr.instances);
          log(buf);
        }
        std::snprintf(buf, sizeof buf, "Continuing %s at MCCFR iteration %llu (round %llu)", resume->info.path.c_str(),
                      (unsigned long long)engine_->iteration(), (unsigned long long)engine_->rounds());
        log(buf);
      }
    }
  }

  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return memory_; }
  Capabilities capabilities() const override {
    const bool pf = kind_ == Kind::kPushfold || (kind_ == Kind::kLoaded && loaded_engine_ == kPushfoldExactId);
    Capabilities c = pf ? pushfold_exact_info().caps : nlhe_mccfr_info().caps;
    c.card_abstraction = bool(bp_);  // MC10: a blueprint's postflop is bucketed
    // UA1 (gui_contracts.md §4.15): a blueprint's postflop nodes serve runout reports (one-card deals, through
    // live_seat_view); NodeFlags::runouts says where. Preflop nodes and the flop deal never do.
    c.runouts = bool(bp_);
    if (kind_ == Kind::kLoaded) {
      c.node_locking = false;  // opened files refuse lock changes (gui_contracts.md §4.13); Solution::locks_json reads
      c.resumable = !pf && loaded_mode_ == "full";
      c.save_modes = save_bit(SaveMode::kStandard) | save_bit(SaveMode::kPreflopOnly) |
                     (loaded_mode_ == "full" ? save_bit(SaveMode::kFull) : 0u);
    }
    return c;
  }
  std::string spot_json() const override { return spot_.normalized; }
  std::string provenance_json() const override {
    if (kind_ == Kind::kLoaded) return loaded_provenance_;
    json p = base_provenance();
    p["iterations"] = iteration();
    return p.dump();
  }

  // ---- Solve
  void set_performance(api::Performance perf, int32_t threads) override {
    perf_ = perf;
    set_current_thread_qos(qos_for(perf));
    const int n = threads > 0 ? threads : default_thread_count();
    if (engine_) engine_->set_threads(n, qos_for(perf));
    if (pool_ && pool_->num_threads() != n) {
      pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{n, 0, qos_for(perf)});
      opts_.pf.pool = pool_.get();
      // The solver keeps the options it was made with: rebuild it with the same state and the new pool.
      if (pf_) {
        auto fresh = std::make_unique<pushfold::Solver>(*cg_, opts_.pf);
        fresh->set_state(pf_->iterations(), pf_->regrets(), pf_->current(), pf_->average_sums());
        pf_ = std::move(fresh);
      }
    } else if (pool_) {
      pool_->set_qos(qos_for(perf));
    }
  }
  int32_t threads() const override {
    if (engine_) return engine_->threads();
    if (pool_) return pool_->num_threads();
    return 0;
  }
  void iterate(uint32_t n) override {
    if (engine_) engine_->run_rounds(n);
    else if (pf_) pf_->step(int64_t(n));
    else throw std::logic_error("a loaded solution does not iterate");
  }
  uint32_t iteration() const override {
    if (engine_) return uint32_t(engine_->rounds());
    if (pf_) return uint32_t(pf_->iterations());
    return loaded_iteration_;
  }
  MetricVec measure() override {
    MetricVec m;
    const uint32_t it = iteration();
    const double to_mbb = 1000.0 / double(spot_.tree->spot().bb);
    const int n = spot_.tree->seats();
    const std::vector<double>& prof = profile();
    std::vector<double> ev(size_t(n), 0.0);
    if (engine_) {
      const auto apr = engine_->avg_pos_regret();
      double mean = 0;
      for (double x : apr) mean += x / double(apr.size());
      m.push_back({"avg_pos_regret_mbb", mean * to_mbb, it});
      m.push_back({"samples", double(engine_->iteration()) * double(n), it});
      const mccfr::TrainerStats st = engine_->stats();
      m.push_back({"pruned_pct",
                   st.prunable_actions ? 100.0 * double(st.pruned_actions) / double(st.prunable_actions) : 0.0, it});
    }
    if (cg_) {
      // MC18: with locks, the locked game's best responses (a locked infoset plays its lock), so nashconv_mbb and
      // the gains converge to 0 at the constrained equilibrium (gui_contracts.md §4.13, lock-aware stop rule).
      const std::vector<uint8_t> lk = engine_ && engine_->locked_infosets() ? locked_flags() : std::vector<uint8_t>{};
      const pushfold::Evaluation e =
          pushfold::evaluate_exact(*cg_, prof, engine_ ? &engine_->pool() : pool_.get(), lk);
      m.push_back({"nashconv_mbb", e.nash_conv_bb * 1000.0, it});
      for (int s = 0; s < n; ++s) ev[size_t(s)] = e.value_bb[size_t(s)] * 1000.0;
      if (!lk.empty()) {
        // gain_pct_seat<s> (the heads-up engine's ids, so Targets::target_seat stops on one seat): % of the
        // starting pot.
        const double pot_bb = double(spot_.view->node(0).pot()) / double(spot_.tree->spot().bb);
        for (int s = 0; s < n; ++s)
          m.push_back({"gain_pct_seat" + std::to_string(s), 100.0 * e.gain_bb[size_t(s)] / pot_bb, it});
      }
    } else if (engine_) {
      const auto rv = nlhe::root_values(engine_->game(), policy(), opts_.metric_deals, opts_.trainer.seed + 7919,
                                        &engine_->pool());
      ev_se_mbb_.assign(size_t(n), 0.0);
      for (int s = 0; s < n; ++s) {
        ev[size_t(s)] = rv.mean[size_t(s)] * to_mbb;
        ev_se_mbb_[size_t(s)] = rv.se[size_t(s)] * to_mbb;
      }
    }
    for (int s = 0; s < n; ++s) m.push_back({"ev_seat" + std::to_string(s), ev[size_t(s)], it});
    last_metrics_ = m;
    return m;
  }
  std::string primary_metric() const override {
    return kind_ == Kind::kPushfold ? "nashconv_mbb" : "avg_pos_regret_mbb";
  }

  // ---- Values
  void value_pass() override {
    if (!no_values_.empty()) return;  // a loaded file without what its values need (load())
    values_iteration_ = iteration();
    if (values_iteration_ == 0) values_iteration_ = 1;  // a loaded file or a fresh build still has values
    value_cache_.clear();
  }
  uint32_t values_iteration() const override { return values_iteration_; }

  // ---- Checkpoints (mccfr.md §8: autosave while Running)
  SaveResult checkpoint(const std::string& file) override {
    SaveContext ctx;
    ctx.solution_id = session::make_uuid_v7();
    ctx.progress.iteration = iteration();
    ctx.progress.metrics = last_metrics_;
    return save(file, SaveMode::kFull, ctx);
  }
  std::string checkpoint_file() const override { return engine_ ? opts_.checkpoint_file : std::string(); }
  double checkpoint_every_s() const override { return engine_ ? opts_.checkpoint_every_s : 0.0; }

  // ---- Node locking (MC18; preflop_locks.hpp, gui_contracts.md §4.13): nlhe_mccfr jobs only.
  api::LockResult set_locks(const std::string& doc, bool apply) override {
    api::LockResult r;
    if (kind_ != Kind::kMccfr || !engine_) {
      r.status = {Code::kUnsupported,
                  kind_ == Kind::kLoaded ? "an opened solution cannot change its locks"
                                         : "node locking needs the nlhe_mccfr engine",
                  ""};
      return r;
    }
    const auto resolve = [this](const std::string& path) {
      LockTarget t;
      std::string p = path;
      if (p.rfind("isolver://", 0) == 0) {
        p = canonical_path(path, t.status);
        if (!t.status.ok()) return t;
      } else if (p.rfind("r:", 0) == 0) {
        t.status = {Code::kUnsupported, "Pio node ids do not exist for preflop-rooted spots", path};
        return t;
      }
      const Walk w = walk(p, t.status);
      if (w.empty()) {
        if (t.status.ok()) t.status = {Code::kNotFound, "no such node", path};
        return t;
      }
      const size_t last = w.size() - 1;
      if (w.is_post(last)) {
        t.status = {Code::kUnsupported, "postflop (bucket) nodes of a blueprint cannot be locked", path};
        return t;
      }
      if (!is_decision(w, last)) {
        t.status = {Code::kInvalidArgument, "not a decision node", path};
        return t;
      }
      const McNode& nd = spot_.view->node(w.pre[last]);
      t.node = w.pre[last];
      t.actor = nd.actor;
      t.path = nd.path;
      for (const api::Action& a : nd.actions) t.actions.push_back(a.token);
      return t;
    };
    PreflopLockPlan plan = plan_preflop_locks(doc, resolve, spot_.view->spot().weights);
    r = std::move(plan.result);
    r.bytes = memory_;
    if (!r.status.ok() || !apply) return r;
    try {
      engine_->set_locks(plan.locks);
    } catch (const std::invalid_argument& e) {
      r.status = {Code::kInvalidArgument, e.what(), "/locks"};
      r.errors.push_back({-1, r.status});
      return r;
    } catch (const std::bad_alloc&) {
      r.status = {Code::kOutOfMemory, "set_locks: the locks were not applied", ""};
      return r;
    }
    const double scale = lock_regret_scale();
    for (const mccfr::InfosetLock& w : plan.writes) engine_->set_strategy(w.node, w.cls, w.strategy, scale);
    r.applied = true;
    locks_json_ = std::move(plan.persistent_json);
    profile_valid_ = false;  // the average strategy now holds the locks
    if (values_iteration_ > 0) value_pass();
    return r;
  }
  std::string locks_json() const override { return kind_ == Kind::kLoaded ? loaded_locks_ : locks_json_; }

  // ---- Queries (MC10: a path may continue past a flop root of a blueprint into its postflop subtree)
  PathResolution resolve(const std::string& path) override {
    PathResolution r;
    const Walk w = walk(path, r.status);
    if (w.empty()) return r;
    r.display_path = r.resolved_path = path_of(w, w.size() - 1);
    return r;
  }
  LineResult line(const std::string& path) override {
    LineResult r;
    const Walk w = walk(path, r.status);
    if (w.empty()) return r;
    LineEval ev(w);
    for (size_t i = 0; i < w.size(); ++i) r.nodes.push_back(header(ev, i, false));
    return r;
  }
  NodeView node(const NodeQuery& q) override {
    NodeView v;
    const Walk w = walk(q.path, v.status);
    if (w.empty()) return v;
    LineEval ev(w);
    fill(ev, q, v);
    return v;
  }
  NavResult navigate(const NodeQuery& q) override {
    NavResult r;
    const Walk w = walk(q.path, r.status);
    if (w.empty()) return r;
    LineEval ev(w);
    if (q.with_line)
      for (size_t i = 0; i < w.size(); ++i) r.line.push_back(header(ev, i, (q.fields & api::kLineFreq) != 0));
    fill(ev, q, r.node);
    return r;
  }
  ChanceView chance(const std::string& path) override {
    ChanceView v;
    const Walk w = walk(path, v.status);
    if (w.empty()) return v;
    const size_t last = w.size() - 1;
    v.path = path_of(w, last);
    if (w.is_post(last)) {
      const TreeNode& tn = tnode(w, last);
      if (tn.kind != gs::NodeKind::kChance) {
        v.status = {Code::kInvalidArgument, "not a chance node", v.path};
        return v;
      }
      v.street = api::Street(street_index(tn.street) + 2);  // the street the card starts
      v.cards_per_deal = 1;
      const CardMask bm = board_mask(w, last);
      for (int c = 0; c < 52; ++c)
        v.cards.push_back((bm >> c) & 1 ? api::CardOutcome{c, api::CardState::kDead, -1}
                                        : api::CardOutcome{c, api::CardState::kDealt, c});
      return v;
    }
    const McNode& nd = spot_.view->node(w.pre.back());
    if (nd.kind != McKind::kFlop) {
      v.status = {Code::kInvalidArgument, "not a chance node", v.path};
      return v;
    }
    // UA1 (unified_app.md §3.3): a flop is offered only where the line goes on into postflop.
    api::detail::flop_chance(v, flop_state(w.pre.back()));
    return v;
  }
  std::string canonical_path(const std::string& any_form, Status& out) override {
    std::string p = any_form;
    const std::string scheme = "isolver://open?";
    if (p.rfind(scheme, 0) == 0) {
      const size_t k = p.find("path=");
      p = k == std::string::npos ? "-" : p.substr(k + 5, p.find('&', k) - (k + 5));
    }
    if (p.rfind("r:", 0) == 0) {
      out = {Code::kUnsupported, "Pio node ids do not exist for preflop-rooted spots", p};
      return {};
    }
    const Walk w = walk(p, out);
    return w.empty() ? std::string() : path_of(w, w.size() - 1);
  }

  // ---- MC11: the heads-up projection of a flop root (gui_contracts.md §4.16; preflop_scope.md §5.6)
  // A path below the projected spot's root (the suffix after the flop step) in that spot's own tree: canonical, or
  // the error of walking it (as describe_tree reads the spot: no hands are needed to walk a tree).
  static std::string projected_node(const spot::HuSpot& hs, const std::string& suffix, Status& out) {
    const ActionTree tree(hs.tree);
    nav::SpotMeta meta;
    for (int s = 0; s < 2; ++s) {
      nav::SeatMeta& m = meta.seats[size_t(s)];
      m.id = hs.seat_id[size_t(s)];
      m.role = s == 0 ? "OOP" : "IP";
      m.stack = tree.config().effective_stack;
      m.start_committed = hs.start_committed[size_t(s)] / hs.chip_unit;
    }
    const nav::Navigator nv(tree, hs.board, std::array<std::vector<Hole>, 2>{}, std::array<std::vector<float>, 2>{},
                            false, std::move(meta));
    return nv.canonical_path(suffix, out);
  }
  api::Projection project(const api::ProjectQuery& q) override {
    api::Projection r;
    std::vector<std::string> steps;
    if (!(q.path.empty() || q.path == "-")) {
      size_t pos = 0;
      for (;;) {
        const size_t end = q.path.find('/', pos);
        steps.push_back(q.path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        if (end == std::string::npos) break;
        pos = end + 1;
      }
    }
    size_t d = steps.size();
    for (size_t i = 0; i < steps.size(); ++i)
      if (!steps[i].empty() && steps[i][0] == 'D') {
        d = i;
        break;
      }
    std::string prefix = "-";
    if (d > 0) {
      prefix.clear();
      for (size_t i = 0; i < d; ++i) prefix += (i ? "/" : "") + steps[i];
    }
    const Walk pw = walk(prefix, r.status);
    if (pw.empty()) return r;
    const int32_t id = pw.pre.back();
    const McNode& fr = spot_.view->node(id);
    if (fr.kind != McKind::kFlop) {
      r.status = {Code::kInvalidArgument, "not a flop root: a projection starts at a heads-up flop root", q.path};
      return r;
    }
    if (fr.live() != 2) {
      r.status = {Code::kUnsupported, "multiway flop root: the exact engine is heads-up", fr.path};
      return r;
    }
    if (d == steps.size()) {
      r.status = {Code::kInvalidArgument, "a projection needs the flop: " + fr.path + "/D<three cards>", q.path};
      return r;
    }
    const auto flop = parse_cards(std::string_view(steps[d]).substr(1));
    if (!flop || flop->size() != 3) {
      r.status = {Code::kInvalidArgument, "the flop step deals three cards", steps[d]};
      return r;
    }
    std::vector<Card> f = *flop;
    std::sort(f.begin(), f.end(), std::greater<Card>());
    if (f[0] == f[1] || f[1] == f[2]) {
      r.status = {Code::kInvalidArgument, "a card is dealt twice", steps[d]};
      return r;
    }
    const std::string board = card_string(f[0]) + card_string(f[1]) + card_string(f[2]);
    r.root_path = fr.path + "/D" + board;
    r.projected_path = "-";
    r.blueprint_tree = q.tree_json.empty();
    const rules::Node& rn = spot_.tree->node(id);
    if (r.blueprint_tree && rn.postflop < 0) {
      r.status = {Code::kUnsupported,
                  "no postflop tree at this flop root: give one (a gs.spot/2 sizes tree) to project it", fr.path};
      return r;
    }
    // A node below the flop decision on the blueprint's tree: validated by the blueprint's own walk, named by its
    // suffix. On a chosen tree it is checked against that tree, once the spot is built (below).
    if (d + 1 < steps.size() && r.blueprint_tree) {
      Status st;
      const Walk fw = walk(q.path, st);
      if (fw.empty()) {
        r.status = st;
        return r;
      }
      r.projected_path = fw.paths.back().substr(r.root_path.size() + 1);
    }
    // The two live seats in seat order (OOP first) and their reach at the root: the spot's ranges times their own
    // average strategy along the line, the board's combos removed.
    LineEval ev(pw);
    std::array<int, 2> live{-1, -1};
    for (int s = 0, n = 0; s < spot_.tree->seats() && n < 2; ++s)
      if (spot_.tree->is_live(id, s)) live[size_t(n++)] = s;
    const CardMask bm = mask_of(f);
    std::array<std::string, 2> ranges;
    for (int k = 0; k < 2; ++k) {
      const std::vector<float> rc = reach(ev, pw.pre.size() - 1, live[size_t(k)]);
      Range range;
      double combos = 0;
      for (int c = 0; c < kNumCombos; ++c)
        if (!(combo_mask(c) & bm) && rc[size_t(c)] > 0) {
          range.set_weight(c, rc[size_t(c)]);
          combos += rc[size_t(c)];
        }
      const std::string& sid = spot_.view->spot().ids[size_t(live[size_t(k)])];
      if (range.empty()) {
        r.status = {Code::kInvalidArgument, sid + " never reaches this flop with any hand", r.root_path};
        return r;
      }
      ranges[size_t(k)] = range.to_string();
      r.seats.push_back(live[size_t(k)]);
      r.seat_ids.push_back(sid);
      r.combos.push_back(combos);
    }
    std::string text;
    try {
      text = spot::postflop_root_spot(spot_.normalized, *spot_.tree, id, board, &ranges,
                                      r.blueprint_tree ? nullptr : &q.tree_json);
    } catch (const std::exception& e) {
      r.status = {Code::kInvalidArgument, e.what(), "/tree"};
      return r;
    }
    const spot::CheckResult cr = spot::check(text);
    if (const api::Diagnostic* e = cr.first_error()) {
      r.status = {Code::kInvalidArgument, e->message, e->pointer};
      return r;
    }
    r.spot_json = cr.normalized_json;
    r.spot_key = cr.spot_key;
    if (d + 1 < steps.size() && !r.blueprint_tree) {
      std::string suffix;
      for (size_t i = d + 1; i < steps.size(); ++i) suffix += (suffix.empty() ? "" : "/") + steps[i];
      Status st;
      r.projected_path = projected_node(*cr.hu, suffix, st);
      if (!st.ok()) {
        r.status = st;
        return r;
      }
    }
    r.pot = spot_.tree->pot(id);
    r.stack = std::min(spot_.tree->behind(id, live[0]), spot_.tree->behind(id, live[1]));
    json df;
    df["kind"] = "hu_flop_projection";
    df["solution_id"] = kind_ == Kind::kLoaded ? loaded_id_ : std::string();
    df["source_spot_key"] = spot_.key;
    df["engine"] = engine_id();
    df["iteration"] = iteration();
    df["path"] = r.root_path;
    df["root"] = fr.path;
    df["board"] = board;
    df["seats"] = r.seats;
    df["seat_ids"] = r.seat_ids;
    df["tree"] = r.blueprint_tree ? "blueprint" : "chosen";
    if (bk_ && bp_ && bp_->root_of_pre(id) >= 0) df["abstraction"] = bk_->fingerprint();
    df["translation"] = {{"prefix", r.root_path}, {"suit_map", {0, 1, 2, 3}}};
    r.derived_from_json = df.dump();
    return r;
  }
  // MC11: the abstract postflop strategy of the blueprint root on `path` (any path at or below its flop decision).
  std::shared_ptr<const session::AbstractRootPolicy> abstract_policy(const std::string& path, Status& out) override {
    const Walk w = walk(path, out);
    if (w.empty()) return nullptr;
    if (w.root < 0) {
      out = {Code::kInvalidArgument, "not a postflop path: give the flop decision <flop root>/D<flop>", path};
      return nullptr;
    }
    if (!post_ready()) {
      out = {Code::kUnsupported, "this solution has no abstract postflop strategy", path};
      return nullptr;
    }
    auto p = std::make_shared<session::AbstractRootPolicy>();
    const int r = w.root;
    p->tree = std::shared_ptr<const ActionTree>(bp_, &bp_->tree_of(r));  // aliasing: keeps the blueprint alive
    p->buckets = bk_->counts();
    p->fingerprint = bk_->fingerprint();
    p->board_buckets = [bk = bk_](std::span<const Card> board, std::span<uint16_t> o) { bk->board_buckets(board, o); };
    const ActionTree& at = *p->tree;
    const nlhe::PostflopPolicy* pol = post_policy();
    p->first.assign(at.size(), ~uint64_t(0));
    size_t total = 0;
    for (uint32_t n = 0; n < at.size(); ++n)
      if (at.node(n).kind == gs::NodeKind::kDecision)
        total += size_t(bk_->buckets(street_index(at.node(n).street))) * at.node(n).num_children;
    p->rows.reserve(total);
    std::vector<double> row(kMaxActions);
    for (uint32_t n = 0; n < at.size(); ++n) {
      const TreeNode& tn = at.node(n);
      if (tn.kind != gs::NodeKind::kDecision) continue;
      p->first[n] = p->rows.size();
      const uint32_t B = bk_->buckets(street_index(tn.street));
      for (uint32_t b = 0; b < B; ++b) {
        pol->row(bp_->public_id(r, n), b, row.data());
        for (int a = 0; a < tn.num_children; ++a) p->rows.push_back(float(row[size_t(a)]));
      }
    }
    return p;
  }

  // MC12a: the LBR evaluator, with a copy of the current strategy (a query: runs on the worker between batches).
  LbrRunner lbr_runner(const api::LbrQuery& q, Status& out) override {
    const rules::PreflopTree& t = *spot_.tree;
    if (t.seats() != 2) {
      out = {Code::kUnsupported, "local best response needs a heads-up solution (this one has " +
                                     std::to_string(t.seats()) + " seats)", ""};
      return {};
    }
    if (!missing_abs_.empty() || !no_values_.empty()) {
      out = {Code::kUnsupported, "lbr: " + (!missing_abs_.empty() ? missing_abs_ : no_values_), ""};
      return {};
    }
    if (q.deals < 1) {
      out = {Code::kInvalidArgument, "lbr: deals must be at least 1", ""};
      return {};
    }
    auto snap = std::make_shared<LbrSnapshot>();
    if (!q.path.empty() && q.path != "-") {
      const Walk w = walk(q.path, out);
      if (w.empty()) return {};
      if (w.root < 0 || w.post.size() != 1) {
        out = {Code::kInvalidArgument, "lbr: a subgame is a flop decision, <flop root>/D<flop>", q.path};
        return {};
      }
      snap->root = bp_->root(w.root).pre;
      for (int i = 0; i < 3; ++i) snap->flop[size_t(i)] = w.board[size_t(i)];
    }
    const nlhe::PreflopGame* g = engine_ ? &engine_->game() : value_game_.get();
    if (!g) {
      out = {Code::kUnsupported, "lbr: no strategy to measure yet", ""};
      return {};
    }
    snap->tree = std::make_shared<rules::PreflopTree>(t);
    snap->tables = tables_;
    snap->hu_combo = hu_combo_;
    snap->settings = game_settings();
    snap->settings.tables = snap->tables.get();
    snap->settings.hu_combo = snap->hu_combo.get();
    snap->profile = profile();
    if (g->has_postflop()) snap->post = std::make_unique<RowsPolicy>(*g, *post_policy());
    json src = {{"engine", engine_id()}, {"iteration", iteration()}, {"spot_key", spot_.key}};
    src["solution_id"] = kind_ == Kind::kLoaded ? loaded_id_ : std::string();
    if (bk_) src["abstraction"] = bk_->fingerprint();
    json seats = json::array();
    const json sp = json::parse(spot_.normalized, nullptr, false);
    if (sp.is_object() && sp.contains("seats"))
      for (const json& s : sp["seats"]) seats.push_back(s.value("id", std::string()));
    src["seats"] = seats;
    src["bb"] = t.spot().bb;
    snap->source = std::move(src);
    return [snap](const api::LbrQuery& query) { return run_lbr(*snap, query); };
  }

  // ---- Save
  SaveResult save(const std::string& file, SaveMode mode, const SaveContext& ctx) override {
    SaveResult r;
    const bool pf = kind_ == Kind::kPushfold || (kind_ == Kind::kLoaded && loaded_engine_ == kPushfoldExactId);
    std::string m;
    switch (mode) {
      case SaveMode::kFull: m = "full"; break;
      case SaveMode::kStandard: m = "standard"; break;
      case SaveMode::kPreflopOnly: m = "preflop_only"; break;
      default: break;
    }
    if (m.empty() || (m == "full" && (pf || (kind_ == Kind::kLoaded && loaded_mode_ != "full")))) {
      r.status = {Code::kUnsupported, "save mode not supported by " + engine_id() + " for this solution", ""};
      return r;
    }
    try {
      PreflopSaveInput in;
      in.solution_id = ctx.solution_id;
      in.save_mode = m;
      in.spot_json = spot_.normalized;
      in.spot_key = spot_.key;
      in.rules_fingerprint = spot_.rules_fp;
      in.tree = spot_.tree.get();
      const std::vector<double>& prof = profile();
      in.profile = prof;
      json prov;
      if (kind_ == Kind::kLoaded) {
        prov = json::parse(loaded_provenance_);
        if (!loaded_id_.empty()) prov["parent_solution_id"] = loaded_id_;
        in.summary_root_json = loaded_summary_root_;
      } else {
        prov = json::parse(solfile::make_provenance(ctx.progress, "cpu", opts_.given.dump(), iteration()));
        const json base = base_provenance();  // not a temporary in the range-for (it would dangle)
        for (auto it = base.begin(); it != base.end(); ++it) prov[it.key()] = it.value();
        if (!parent_id_.empty()) prov["parent_solution_id"] = parent_id_;
        json root = json::object();
        json evs = json::array();
        json metrics = json::object();
        double samples = 0;
        for (const api::Metric& x : ctx.progress.metrics.empty() ? last_metrics_ : ctx.progress.metrics) {
          if (!std::isfinite(x.value)) continue;
          metrics[x.id] = x.value;
          if (x.id == "samples") samples = x.value;
        }
        for (int s = 0; s < spot_.tree->seats(); ++s) {
          const std::string id = "ev_seat" + std::to_string(s);
          evs.push_back(metrics.contains(id) ? metrics[id] : json(0.0));
        }
        root["ev"] = evs;
        if (!ev_se_mbb_.empty()) root["ev_se"] = ev_se_mbb_;  // sampled estimates (metric_deals deals)
        root["iteration"] = iteration();
        root["samples"] = samples;
        root["metrics"] = metrics;
        in.summary_root_json = root.dump();
      }
      in.provenance_json = prov.dump();
      in.summary_preflop_json = summary_preflop(prof);
      in.locks_json = locks_json();  // MC18: the rows they lock are already in strategy/preflop
      std::vector<float> regrets;
      std::vector<double> averages;
      std::string raw_r, raw_a;
      BlueprintSaveInput bsi;
      std::array<std::string, 3> raw_post;
      if (bp_ && m != "preflop_only") {
        if (!bk_) {
          r.status = {Code::kUnsupported,
                      (missing_abs_.empty() ? std::string("abstraction file not found") : missing_abs_) +
                          ": only a preflop_only save is possible",
                      ""};
          return r;
        }
        bsi.game = &game();
        bsi.abstraction_json = abs_json_;
        if (engine_) {
          bsi.policy = &engine_->postflop_policy();
          bsi.regrets = [this](uint32_t node, uint32_t cls) { return engine_->regrets(node, cls); };
          bsi.averages = [this](uint32_t node, uint32_t cls) { return engine_->averages(node, cls); };
        } else {
          const char* names[3] = {"strategy/flop/buckets", "strategy/turn/buckets", "strategy/river/buckets"};
          for (int slot = 0; slot < 3; ++slot) raw_post[size_t(slot)] = raw_section(*loaded_file_, names[slot]);
          in.raw_postflop = &raw_post;
        }
        in.blueprint = &bsi;
      }
      if (m == "full") {
        if (kind_ == Kind::kLoaded) {
          in.state_json = loaded_state_;
          raw_r = raw_section(*loaded_file_, "state/regrets");
          raw_a = raw_section(*loaded_file_, "state/averages");
          in.raw_regrets = &raw_r;
          in.raw_averages = &raw_a;
        } else {
          if (!in.blueprint) {
            engine_->export_tables(regrets, averages);
            in.regrets = regrets;
            in.averages = averages;
          }
          in.state_json = state_to_json(engine_->state(), opts_.prune_c).dump();
        }
      }
      r = save_preflop(file, in);
      if (r.status.ok() && kind_ == Kind::kLoaded) {
        loaded_provenance_ = in.provenance_json;
        loaded_id_ = ctx.solution_id;
        if (m != "full") loaded_mode_ = m;
      }
    } catch (const std::bad_alloc&) {
      r = SaveResult{};
      r.status = {Code::kOutOfMemory, "out of memory while saving", ""};
    } catch (const std::exception& e) {
      r = SaveResult{};
      r.status = {Code::kInternal, e.what(), ""};
    }
    return r;
  }

  // ---- Loaded solutions
  void load(const std::string& path, const std::string& abstraction_file = {}) {
    loaded_file_ = std::make_unique<PreflopFile>(read_preflop_header(path));
    const PreflopFile& f = *loaded_file_;
    try {
      spot_ = load_spot(f.spot_json);
    } catch (const std::exception& e) {
      throw solfile::FormatError(std::string("gs.sol: the stored spot does not compile: ") + e.what());
    }
    if (spot_.normalized != f.spot_json) throw solfile::FormatError("gs.sol: the stored spot is not normalized");
    if (f.blueprint) {
      try {
        bp_ = std::make_shared<const nlhe::Blueprint>(*spot_.tree, spot_.normalized);
      } catch (const std::exception& e) {
        throw solfile::FormatError(std::string("gs.sol: the stored spot's postflop trees do not build: ") + e.what());
      }
      init_post_nav();
      abs_json_ = f.abstraction_json;
      try {
        bk_ = std::make_shared<const nlhe::Bucketing>(
            nlhe::Bucketing::load(f.abstraction_fingerprint, !abstraction_file.empty()
                                                                 ? abstraction_file
                                                                 : hint_near(f.abstraction_file_hint, path)));
        if (bk_->counts() != f.buckets) throw solfile::FormatError("gs.sol: layout.buckets differ from the abstraction's");
      } catch (const solfile::FormatError&) {
        throw;
      } catch (const std::exception& e) {
        // Preflop browses; postflop nodes answer kUnsupported (gsol_format.md §8.5).
        bk_.reset();
        const std::string what = e.what();
        missing_abs_ = what.rfind("abstraction file not found", 0) == 0 ? what : "abstraction file not found: " + what;
        // UA1: the file the user chose (OpenOptions::abstraction_file) is named, so the app can say why it failed.
        if (!abstraction_file.empty() && what.find(abstraction_file) == std::string::npos)
          missing_abs_ = "abstraction file not found: " + abstraction_file + " (" + what + ")";
      }
    }
    if (f.blueprint && bk_) {
      // The tree check needs the game (bucket counts give the value offsets): done below.
    } else if (!f.blueprint) {
      verify_tree(f, *spot_.tree);
    } else if (rules_fingerprint(f.spot_json) != f.rules_fingerprint) {
      throw solfile::FormatError("gs.sol: rules_fingerprint does not match the stored spot");
    }
    loaded_profile_ = read_profile(f, *spot_.tree);
    loaded_engine_ = f.engine;
    loaded_mode_ = f.save_mode;
    loaded_provenance_ = f.provenance_json;
    loaded_summary_root_ = f.summary_root_json;
    loaded_state_ = f.state_json;
    loaded_locks_ = f.locks_json;
    loaded_id_ = f.info.header["solution_id"].as_string("solution_id");
    const json root = json::parse(f.summary_root_json, nullptr, false);
    loaded_iteration_ = root.is_object() && root.contains("iteration") ? root["iteration"].get<uint32_t>() : 0;
    const json prov = json::parse(f.provenance_json, nullptr, false);
    if (prov.is_object() && prov.value("terminal_model", "true_game") == "independent_classes") {
      // Values in the file's own model when its tables are at hand; else the true game (a display estimate).
      try {
        tables_ = load_tables(spot_.tree->seats(), TerminalModel::kIndependentClasses, "", {});
        opts_.model = TerminalModel::kIndependentClasses;
      } catch (const std::exception&) {
      }
    }
    // MC19: an opened file values with the default value options (they are not saved), or the tests' budget
    // (set_open_value_options).
    {
      const Options d = open_value_options();
      opts_.value_deals = d.value_deals;
      opts_.value_se_bb = d.value_se_bb;
      opts_.value_seconds = d.value_seconds;
    }
    if (spot_.tree->seats() == 2 && opts_.model == TerminalModel::kTrueGame && prov.is_object() &&
        prov.value("showdown", "dealt") == "expected")
      hu_combo_ = load_hu_combo("", false, {});
    // MC8: EQR leaves value with their equities: from the tables_dir the solve was given (provenance options),
    // else the gs_equity cache, nothing generated on open. Not at hand (e.g. the file was copied to a machine
    // without the three-way table): the preflop strategies still browse, without values (as a blueprint whose
    // abstraction is missing); the reason is kept in no_values_.
    if (nlhe::eqr_needs(*spot_.tree, f.blueprint && bk_ ? bp_.get() : nullptr).leaves) {
      std::vector<std::string> dirs;
      if (prov.is_object() && prov.contains("options") && prov["options"].is_object()) {
        const json& o = prov["options"];
        if (o.contains("tables_dir") && o["tables_dir"].is_string() && !o["tables_dir"].get<std::string>().empty())
          dirs.push_back(o["tables_dir"].get<std::string>());
      }
      dirs.push_back("");  // the gs_equity cache
      std::string why;
      for (const std::string& dir : dirs) {
        try {
          leaf_ = load_leaf_equity(*spot_.tree, f.blueprint && bk_ ? bp_.get() : nullptr, dir, {}, false);
          break;
        } catch (const std::exception& e) {
          why = e.what();  // the last attempt's (the cache's, naming the command that generates a table)
        }
      }
      if (!leaf_) no_values_ = "leaf_model eqr: no values (the leaf equities are not at hand): " + why;
    }
    pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{0, 0, ThreadQos::kUserInitiated});
    value_game_ = std::make_unique<nlhe::PreflopGame>(*spot_.tree, game_settings());
    memory_ = uint64_t(loaded_profile_.size()) * 8;
    values_iteration_ = std::max<uint32_t>(1, loaded_iteration_);
    if (f.blueprint && bk_) {
      verify_blueprint_tree(f, *value_game_);
      loaded_post_ = std::make_unique<FilePostflopPolicy>(f, *value_game_);
      memory_ += loaded_post_->bytes() + bk_->table_bytes();
    }
    // MC19: a blueprint whose abstraction is not at hand still values its preflop: its postflop strategy cannot be
    // read (no buckets), so value_game_ pays its flop roots as the spot's leaf model (equity or EQR), the fallback
    // of a solve without an abstraction (mc10.md): an approximation of the blueprint's postflop play, documented
    // in mccfr.md §7; the flop roots say "abstraction missing".
    if (!no_values_.empty()) values_iteration_ = 0;
  }

  void load_pfref(const std::string& path) {
    const pushfold::Pfref ref = pushfold::read_pfref_file(path);
    try {
      spot_ = load_spot(pushfold::pushfold_spot_json(pushfold::spot_of(ref)));
    } catch (const std::exception& e) {
      throw solfile::FormatError(std::string("gs.pfref: the reference's spot does not compile: ") + e.what());
    }
    loaded_profile_ = pushfold::profile_of(ref, *spot_.tree);
    loaded_engine_ = kPushfoldExactId;
    loaded_mode_ = "standard";
    json prov = {{"engine", kPushfoldExactId},
                 {"source", "gs.pfref/1"},
                 {"reference", ref.source},
                 {"solver", ref.solver},
                 {"tables", ref.tables},
                 {"terminal_model", ref.terminal_model},
                 {"nash_conv_bb", ref.nash_conv_bb}};
    loaded_provenance_ = prov.dump();
    json evs = json::array();
    for (double v : ref.value_bb) evs.push_back(v * 1000.0);
    loaded_summary_root_ = json{{"ev", evs}, {"iteration", 0}, {"metrics", {{"nashconv_mbb", ref.nash_conv_bb * 1000}}}}.dump();
    loaded_id_ = "";
    loaded_iteration_ = 0;
    pushfold::TerminalModel m = TerminalModel::kTrueGame;
    if (pushfold::parse_terminal_model(ref.terminal_model, m) && m == TerminalModel::kIndependentClasses) {
      try {
        tables_ = load_tables(spot_.tree->seats(), m, "", {});
        opts_.model = m;
      } catch (const std::exception&) {
      }
    }
    pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{0, 0, ThreadQos::kUserInitiated});
    value_game_ = std::make_unique<nlhe::PreflopGame>(*spot_.tree, game_settings());
    memory_ = uint64_t(loaded_profile_.size()) * 8;
    values_iteration_ = 1;
  }

 private:
  std::string engine_id() const {
    if (kind_ == Kind::kLoaded) return loaded_engine_;
    return kind_ == Kind::kPushfold ? kPushfoldExactId : kNlheMccfrId;
  }
  nlhe::GameSettings game_settings() const {
    nlhe::GameSettings g = spot_.settings;
    g.model = opts_.model;
    g.tables = tables_.get();
    g.hu_combo = hu_combo_.get();
    g.leaf = leaf_;
    g.leaf_unvalued = !leaf_ && !no_values_.empty();  // a loaded file browsing without its leaf equities
    if (bp_ && bk_) {
      g.blueprint = bp_;
      g.buckets = bk_;
      g.prune_c = opts_.prune_c;
    }
    return g;
  }
  // MC10: the blueprint's postflop trees and card buckets (build: options; throws BuildError / invalid_argument).
  void setup_blueprint(const LogFn& log, const std::string& resume_path) {
    if (opts_.model != TerminalModel::kTrueGame)
      throw std::invalid_argument("engine options: a blueprint with postflop plays the true game (terminal_model true_game)");
    try {
      bp_ = std::make_shared<const nlhe::Blueprint>(*spot_.tree, spot_.normalized);
    } catch (const std::exception& e) {
      throw std::invalid_argument(std::string("/tree/postflop: ") + e.what());
    }
    try {
      bk_ = std::make_shared<const nlhe::Bucketing>(
          nlhe::Bucketing::load(opts_.abs_fingerprint, hint_near(opts_.abs_file_hint, resume_path)));
    } catch (const std::exception& e) {
      throw BuildError(Code::kUnsupported, e.what());
    }
    if (opts_.buckets_given && opts_.buckets != bk_->counts())
      throw std::invalid_argument("engine options: buckets {" + std::to_string(opts_.buckets[0]) + ", " +
                                  std::to_string(opts_.buckets[1]) + ", " + std::to_string(opts_.buckets[2]) +
                                  "} differ from the abstraction's {" + std::to_string(bk_->buckets(0)) + ", " +
                                  std::to_string(bk_->buckets(1)) + ", " + std::to_string(bk_->buckets(2)) + "}");
    json ab = {{"fingerprint", bk_->fingerprint()}};
    ab["id"] = !opts_.abs_id.empty() ? opts_.abs_id : bk_->is_synthetic() ? bk_->fingerprint() : bk_->file_name();
    ab["file_hint"] = !opts_.abs_file_hint.empty() ? std::filesystem::path(opts_.abs_file_hint).filename().string()
                                                   : bk_->file_name();
    abs_json_ = ab.dump();
    init_post_nav();
    const auto& c = bp_->counts();
    char buf[400];
    std::snprintf(buf, sizeof buf,
                  "Blueprint postflop: %lld roots, %lld templates, %lld nodes; decisions flop %lld, turn %lld, river "
                  "%lld; buckets %u / %u / %u (%s)",
                  (long long)c.roots, (long long)c.templates, (long long)c.nodes, (long long)c.decisions[0],
                  (long long)c.decisions[1], (long long)c.decisions[2], bk_->buckets(0), bk_->buckets(1),
                  bk_->buckets(2), bk_->fingerprint().c_str());
    log(buf);
  }
  void init_post_nav() {
    street_base_.clear();
    for (int t = 0; t < bp_->num_templates(); ++t) {
      const ActionTree& at = bp_->template_tree(t);
      std::vector<std::array<int32_t, 2>> base(at.size());
      for (uint32_t i = 0; i < at.size(); ++i) {
        const TreeNode& n = at.node(i);
        if (n.parent < 0 || at.node(uint32_t(n.parent)).kind == gs::NodeKind::kChance) base[i] = n.commit;
        else base[i] = base[size_t(n.parent)];
      }
      street_base_.push_back(std::move(base));
    }
  }
  bool post_ready() const { return bp_ && bk_; }
  const nlhe::PostflopPolicy* post_policy() const {
    if (engine_ && post_ready()) return &engine_->postflop_policy();
    return loaded_post_.get();
  }
  nlhe::Policy policy() {
    return nlhe::Policy{profile(), post_ready() ? post_policy() : nullptr};
  }
  uint64_t tables_bytes() const {
    if (!tables_) return 0;
    const auto& t = *tables_;
    return 8 * uint64_t(t.w2.size() + t.eq2.size() + t.w3.size() + t.s3.size() + t.d3.size());
  }
  json base_provenance() const {
    json p = json::object();
    p["engine"] = engine_id();
    p["engine_version"] = "0.6.0";
    p["leaf_model"] = spot_.tree ? rules::leaf_kind_name(spot_.tree->spot().leaf.kind) : "equity";
    p["terminal_model"] = pushfold::terminal_model_name(opts_.model);
    p["showdown"] = hu_combo_ ? "expected" : "dealt";
    p["threads"] = threads();
    if (tables_) p["tables"] = tables_->provenance;
    if (engine_) {
      const auto& o = engine_->options();
      p["sampler"] = "es";
      p["mode"] = mccfr::mode_name(o.mode);
      p["seed"] = o.seed;
      p["batch"] = o.batch;
      p["traversals_per_iteration"] = o.iterations_per_round;
      p["mccfr_iterations"] = engine_->iteration();
      p["sampling"] = spot_.full_ranges ? "fisher_yates" : "rejection";
      if (!ev_se_mbb_.empty())  // ev_seat<s> are sampled: over how many deals, and their standard errors
        p["ev_estimate"] = {{"deals", opts_.metric_deals}, {"se_mbb", ev_se_mbb_}};
    } else if (pf_) {
      p["algorithm"] = pushfold::algorithm_name(opts_.pf.algorithm);
      p["alpha"] = opts_.pf.alpha;
      p["beta"] = opts_.pf.beta;
      p["gamma"] = opts_.pf.gamma;
    }
    return p;
  }

  // MC18: per decision (PreflopTree order) and class, whether the trainer locks the infoset
  // (pushfold::evaluate_exact's `locked`).
  std::vector<uint8_t> locked_flags() const {
    const auto& dec = spot_.tree->decision_nodes();
    std::vector<uint8_t> f(dec.size() * size_t(K), 0);
    for (size_t d = 0; d < dec.size(); ++d)
      for (int c = 0; c < K; ++c) f[d * size_t(K) + size_t(c)] = engine_->locked(uint32_t(dec[d]), uint32_t(c));
    return f;
  }
  // E10b's reg_scale for "lock": false rows: a power of two near the starting pot in chips, over 1024 (one MCCFR
  // regret update at a reached infoset is of the order of the pot, so the written row has little inertia),
  // clamped to [2^-24, 1].
  double lock_regret_scale() const {
    const double pot = std::max(1.0, double(spot_.view->node(0).pot()));
    return std::clamp(std::exp2(std::round(std::log2(pot / 1024.0))), std::exp2(-24.0), 1.0);
  }

  // The current average strategy as a profile (cached per iteration).
  const std::vector<double>& profile() {
    if (kind_ == Kind::kLoaded) return loaded_profile_;
    const uint64_t key = engine_ ? engine_->iteration() : uint64_t(pf_->iterations());
    if (!profile_valid_ || key != profile_key_) {
      profile_ = engine_ ? engine_->average_profile() : pf_->average();
      profile_key_ = key;
      profile_valid_ = true;
    }
    return profile_;
  }
  // ---- Walks: a path's nodes, preflop (McTree ids) then postflop (one blueprint root's template nodes)
  struct Walk {
    std::vector<int32_t> pre;      // McTree ids from the root (empty: the walk failed)
    int root = -1;                 // blueprint root of the postflop part (-1: none)
    std::vector<uint32_t> post;    // template node ids from the template root
    std::vector<uint8_t> nboard;   // per postflop node: board cards dealt there (3 to 5)
    std::vector<std::string> paths;  // per postflop node: canonical path
    std::vector<Card> board;       // every board card on the path (flop sorted, then turn, river)
    bool empty() const { return pre.empty(); }
    size_t size() const { return pre.size() + post.size(); }
    bool is_post(size_t i) const { return i >= pre.size(); }
    size_t pj(size_t i) const { return i - pre.size(); }
  };
  static Walk fail(Walk& w) {
    w.pre.clear();
    w.post.clear();
    w.root = -1;
    return std::move(w);
  }
  Walk walk(const std::string& path, Status& err) const {
    Walk w;
    err = {};
    std::vector<std::string> steps;
    if (!(path.empty() || path == "-")) {
      size_t pos = 0;
      for (;;) {
        const size_t end = path.find('/', pos);
        steps.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        if (end == std::string::npos) break;
        pos = end + 1;
      }
    }
    size_t d = steps.size();
    for (size_t i = 0; i < steps.size(); ++i) {
      const std::string& st = steps[i];
      const size_t colon = st.find(':');
      const std::string act = colon == std::string::npos ? st : st.substr(colon + 1);
      if (!act.empty() && act[0] == 'D') {
        d = i;
        break;
      }
    }
    std::string prefix = "-";
    if (d > 0) {
      prefix.clear();
      for (size_t i = 0; i < d; ++i) prefix += (i ? "/" : "") + steps[i];
    }
    w.pre = spot_.view->walk(d == steps.size() ? path : prefix, err);
    if (w.pre.empty() || d == steps.size()) return w;
    const McNode& fr = spot_.view->node(w.pre.back());
    if (fr.kind != McKind::kFlop) {
      err = {Code::kNotFound, "not a chance node", steps[d]};
      return fail(w);
    }
    const int r = bp_ ? bp_->root_of_pre(w.pre.back()) : -1;
    if (r >= 0 && !bk_) {
      err = {Code::kUnsupported, missing_abs_.empty() ? "abstraction file not found" : missing_abs_, steps[d]};
      return fail(w);
    }
    if (r < 0) {
      err = {Code::kNotFound, "postflop is not part of this solution", steps[d]};
      return fail(w);
    }
    // The flop: three cards in one D step (any order; the canonical form sorts them, node_paths.md §8).
    if (steps[d].find(':') != std::string::npos) {
      err = {Code::kInvalidArgument, "a deal has no seat", steps[d]};
      return fail(w);
    }
    const auto flop = parse_cards(std::string_view(steps[d]).substr(1));
    if (!flop || flop->empty()) {
      err = {Code::kInvalidArgument, "malformed step", steps[d]};
      return fail(w);
    }
    if (flop->size() != 3) {
      err = {Code::kNotFound, "a flop root deals three cards", steps[d]};
      return fail(w);
    }
    std::vector<Card> f = *flop;
    std::sort(f.begin(), f.end(), std::greater<Card>());
    if (f[0] == f[1] || f[1] == f[2]) {
      err = {Code::kInvalidArgument, "a card is dealt twice", steps[d]};
      return fail(w);
    }
    w.root = r;
    w.board = f;
    w.post.push_back(0);
    w.nboard.push_back(3);
    w.paths.push_back(fr.path + "/D" + card_string(f[0]) + card_string(f[1]) + card_string(f[2]));
    const ActionTree& at = bp_->tree_of(r);
    const nlhe::PostflopRoot& root = bp_->root(r);
    for (size_t i = d + 1; i < steps.size(); ++i) {
      std::string st = steps[i];
      if (st.empty()) {
        err = {Code::kInvalidArgument, "empty path step", st};
        return fail(w);
      }
      const uint32_t cur = w.post.back();
      const TreeNode& tn = at.node(cur);
      const auto kids = at.children(cur);
      std::string seat;
      if (const size_t colon = st.find(':'); colon != std::string::npos) {
        seat = st.substr(0, colon);
        st = st.substr(colon + 1);
      }
      if (tn.kind == gs::NodeKind::kChance) {
        const auto c = st.size() > 1 && st[0] == 'D' ? parse_cards(std::string_view(st).substr(1)) : std::nullopt;
        if (!seat.empty() || !c || c->size() != 1) {
          err = {c && c->size() > 1 ? Code::kNotFound : Code::kInvalidArgument,
                 c && c->size() > 1 ? "the turn and the river deal one card" : "malformed step", steps[i]};
          return fail(w);
        }
        if (std::find(w.board.begin(), w.board.end(), (*c)[0]) != w.board.end()) {
          err = {Code::kNotFound, "the card is already on the board", steps[i]};
          return fail(w);
        }
        w.board.push_back((*c)[0]);
        w.post.push_back(kids[0]);
        w.nboard.push_back(uint8_t(w.board.size()));
        w.paths.push_back(w.paths.back() + "/D" + card_string((*c)[0]));
        continue;
      }
      if (!st.empty() && st[0] == 'D') {
        err = {Code::kNotFound, "not a chance node", steps[i]};
        return fail(w);
      }
      if (tn.kind != gs::NodeKind::kDecision) {
        err = {Code::kNotFound, "no action after a terminal", steps[i]};
        return fail(w);
      }
      const int actor_seat = tn.player == 0 ? root.oop : root.ip;
      if (!seat.empty() && seat != spot_.view->spot().ids[size_t(actor_seat)]) {
        err = {Code::kInvalidArgument, "seat prefix does not match the actor", steps[i]};
        return fail(w);
      }
      int32_t next = -1;
      for (size_t a = 0; a < kids.size(); ++a)
        if (to_string(at.node(kids[a]).action) == st) next = int32_t(kids[a]);
      if (next < 0) {
        const bool well_formed = st == "F" || st == "X" || st == "C" ||
                                 ((st[0] == 'R' || st[0] == 'A' || st[0] == 'B') && st.size() > 1 &&
                                  std::all_of(st.begin() + 1, st.end(), [](char c) { return c >= '0' && c <= '9'; }));
        err = {well_formed ? Code::kNotFound : Code::kInvalidArgument, well_formed ? "no such action" : "malformed step",
               steps[i]};
        return fail(w);
      }
      w.post.push_back(uint32_t(next));
      w.nboard.push_back(w.nboard.back());
      w.paths.push_back(w.paths.back() + "/" + st);
    }
    return w;
  }
  // UA1 (gui_contracts.md §4.15): what a flop root of this solution leads to (kNone for any other preflop node).
  api::PostflopState flop_state(int32_t pre) const {
    const McNode& nd = spot_.view->node(pre);
    if (nd.kind != McKind::kFlop) return api::PostflopState::kNone;
    if (nd.live() > 2) return api::PostflopState::kMultiway;
    if (!bp_ || bp_->root_of_pre(pre) < 0) return api::PostflopState::kNoPostflop;
    return bk_ ? api::PostflopState::kAvailable : api::PostflopState::kAbstractionMissing;
  }
  std::string path_of(const Walk& w, size_t i) const {
    return w.is_post(i) ? w.paths[w.pj(i)] : spot_.view->node(w.pre[i]).path;
  }
  const TreeNode& tnode(const Walk& w, size_t i) const { return bp_->tree_of(w.root).node(w.post[w.pj(i)]); }
  uint32_t public_id(const Walk& w, size_t i) const {
    return w.is_post(i) ? bp_->public_id(w.root, w.post[w.pj(i)]) : uint32_t(w.pre[i]);
  }
  CardMask board_mask(const Walk& w, size_t i) const {
    CardMask m = 0;
    if (!w.is_post(i)) return m;
    for (size_t b = 0; b < w.nboard[w.pj(i)]; ++b) m |= card_bit(w.board[b]);
    return m;
  }
  bool is_decision(const Walk& w, size_t i) const {
    return w.is_post(i) ? tnode(w, i).kind == gs::NodeKind::kDecision
                        : spot_.view->node(w.pre[i]).kind == McKind::kDecision;
  }
  int actor_of(const Walk& w, size_t i) const {
    if (!w.is_post(i)) return spot_.view->node(w.pre[i]).actor;
    const TreeNode& tn = tnode(w, i);
    if (tn.kind != gs::NodeKind::kDecision) return -1;
    return tn.player == 0 ? bp_->root(w.root).oop : bp_->root(w.root).ip;
  }
  int num_actions(const Walk& w, size_t i) const {
    if (!is_decision(w, i)) return 0;
    return w.is_post(i) ? tnode(w, i).num_children : int(spot_.view->node(w.pre[i]).actions.size());
  }
  // The child index taken at line node i (i + 1 < size).
  int taken(const Walk& w, size_t i) const {
    if (i + 1 < w.pre.size()) return spot_.view->node(w.pre[i + 1]).index_in_parent;
    if (!w.is_post(i)) return 0;  // the flop root's only child
    const auto kids = bp_->tree_of(w.root).children(w.post[w.pj(i)]);
    const auto it = std::find(kids.begin(), kids.end(), w.post[w.pj(i) + 1]);
    return int(it - kids.begin());
  }

  // Per-query cache of strategy rows (actions x 1326, every combo) along a walk.
  struct LineEval {
    explicit LineEval(const Walk& walk) : w(walk), strat(walk.size()), buckets(walk.size()) {}
    const Walk& w;
    std::vector<std::vector<float>> strat;
    std::vector<std::vector<uint16_t>> buckets;  // postflop decisions: the bucket per combo
  };
  static const std::vector<int>& class_combos(int cls) {
    static const std::vector<std::vector<int>> t = [] {
      std::vector<std::vector<int>> v(K);
      for (int c = 0; c < kNumCombos; ++c) v[size_t(hand_class_of_combo(c))].push_back(c);
      return v;
    }();
    return t[size_t(cls)];
  }
  const std::vector<uint16_t>& buckets_at(LineEval& ev, size_t i) {
    std::vector<uint16_t>& b = ev.buckets[i];
    if (b.empty()) {
      b.assign(kNumCombos, cardabs::kNoBucket);
      bk_->board_buckets(std::span<const Card>(ev.w.board.data(), ev.w.nboard[ev.w.pj(i)]), b);
    }
    return b;
  }
  const std::vector<float>& strat_at(LineEval& ev, size_t i) {
    std::vector<float>& out = ev.strat[i];
    if (!out.empty()) return out;
    const Walk& w = ev.w;
    const size_t k = size_t(num_actions(w, i));
    out.assign(k * kNumCombos, 0.f);
    if (!w.is_post(i)) {
      const rules::Node& rn = spot_.tree->node(w.pre[i]);
      const std::vector<double>& p = profile();
      const double* base = p.data() + size_t(K) * size_t(spot_.tree->action_offset(rn.decision));
      for (int cls = 0; cls < K; ++cls)
        for (int c : class_combos(cls))
          for (size_t a = 0; a < k; ++a) out[a * kNumCombos + size_t(c)] = float(base[size_t(cls) * k + a]);
      return out;
    }
    const std::vector<uint16_t>& bk = buckets_at(ev, i);
    const uint32_t node = public_id(w, i);
    const nlhe::PostflopPolicy* pol = post_policy();
    std::vector<double> rows;  // per bucket, computed once
    std::vector<uint8_t> done;
    const uint32_t B = bk_->buckets(street_index(tnode(w, i).street));
    rows.assign(size_t(B) * k, 0.0);
    done.assign(B, 0);
    for (int c = 0; c < kNumCombos; ++c) {
      const uint16_t b = bk[size_t(c)];
      if (b == cardabs::kNoBucket) continue;
      if (!done[b]) {
        pol->row(node, b, rows.data() + size_t(b) * k);
        done[b] = 1;
      }
      for (size_t a = 0; a < k; ++a) out[a * kNumCombos + size_t(c)] = float(rows[size_t(b) * k + a]);
    }
    return out;
  }
  // Seat's reach per combo at line node `upto`: initial weights times its own strategy along the line, zero on
  // the board dealt by then.
  std::vector<float> reach(LineEval& ev, size_t upto, int seat) {
    const Walk& w = ev.w;
    const auto& wt = spot_.view->spot().weights[size_t(seat)];
    std::vector<float> r(wt.begin(), wt.end());
    for (size_t i = 0; i < upto; ++i) {
      if (!is_decision(w, i) || actor_of(w, i) != seat) continue;
      const std::vector<float>& st = strat_at(ev, i);
      const size_t a = size_t(taken(w, i));
      for (int c = 0; c < kNumCombos; ++c) r[size_t(c)] *= st[a * kNumCombos + size_t(c)];
    }
    const CardMask bm = board_mask(w, upto);
    if (bm)
      for (int c = 0; c < kNumCombos; ++c)
        if (combo_mask(c) & bm) r[size_t(c)] = 0.f;
    return r;
  }
  std::vector<double> action_freq(LineEval& ev, size_t i, const std::vector<float>& r) {
    const size_t k = size_t(num_actions(ev.w, i));
    std::vector<double> f(k, 0.0);
    double tot = 0;
    const std::vector<float>& st = strat_at(ev, i);
    for (int c = 0; c < kNumCombos; ++c) {
      if (!(r[size_t(c)] > 0)) continue;
      for (size_t a = 0; a < k; ++a) f[a] += double(r[size_t(c)]) * st[a * kNumCombos + size_t(c)];
      tot += r[size_t(c)];
    }
    for (double& x : f) x = tot > 0 ? x / tot : 0;
    return f;
  }
  // A postflop action of template node `node` (as the heads-up navigator labels it: street bet-to amounts).
  api::Action post_action(int r, uint32_t node, int a) const {
    const ActionTree& at = bp_->tree_of(r);
    const nlhe::PostflopRoot& root = bp_->root(r);
    const auto& base = street_base_[size_t(root.tmpl)];
    const TreeNode& n = at.node(node);
    const TreeNode& c = at.node(at.children(node)[size_t(a)]);
    const int actor = n.player, opp = 1 - actor;
    const int64_t sc_actor = n.commit[actor] - base[node][actor];
    const int64_t sc_opp = n.commit[opp] - base[node][opp];
    const int64_t pot = root.pot + n.commit[0] + n.commit[1], to_call = sc_opp - sc_actor;
    api::Action x;
    x.seat = actor == 0 ? root.oop : root.ip;
    x.total_commit = root.c_pre + c.commit[actor];
    x.token = to_string(c.action);  // pio_token stays empty: no Pio ids in a preflop-rooted tree (mccfr.md §7)
    switch (c.action.kind) {
      case gs::ActionKind::kFold:
        x.kind = ActionKind::kFold;
        x.street_to = sc_actor;
        x.label = "Fold";
        break;
      case gs::ActionKind::kCheck:
        x.kind = ActionKind::kCheck;
        x.street_to = sc_actor;
        x.label = "Check";
        break;
      case gs::ActionKind::kCall:
        x.kind = ActionKind::kCall;
        x.street_to = sc_opp;
        x.label = "Call";
        break;
      default: {
        x.kind = c.action.kind == gs::ActionKind::kBet     ? ActionKind::kBet
                 : c.action.kind == gs::ActionKind::kRaise ? ActionKind::kRaise
                                                           : ActionKind::kAllIn;
        x.street_to = c.action.amount;
        if (to_call > 0) x.pot_fraction = double(x.street_to) / double(pot + to_call);
        else x.pot_fraction = pot > 0 ? double(x.street_to - sc_actor) / double(pot) : 0;
        x.label = (x.kind == ActionKind::kBet     ? "Bet "
                   : x.kind == ActionKind::kRaise ? "Raise to "
                                                  : "All-in ") +
                  std::to_string(x.street_to);
        const double f = x.pot_fraction;
        x.bucket = x.kind == ActionKind::kAllIn ? api::SizeBucket::kAllIn
                   : f < 0.40                    ? api::SizeBucket::kSmall
                   : f <= 0.80                   ? api::SizeBucket::kMedium
                   : f <= 1.25                   ? api::SizeBucket::kLarge
                                                 : api::SizeBucket::kOverbet;
        break;
      }
    }
    return x;
  }
  NodeHeader header(LineEval& ev, size_t i, bool line_freq) {
    const Walk& w = ev.w;
    NodeHeader h;
    h.path = path_of(w, i);
    if (!w.is_post(i)) {
      const McNode& nd = spot_.view->node(w.pre[i]);
      h.kind = nd.kind == McKind::kDecision ? api::NodeKind::kDecision
               : nd.kind == McKind::kFold   ? api::NodeKind::kTerminalFold
               : nd.kind == McKind::kFlop   ? api::NodeKind::kChance
                                            : api::NodeKind::kTerminalShowdown;
      h.street = api::Street::kPreflop;
      h.actor = nd.kind == McKind::kDecision ? nd.actor : -1;
      h.pot = nd.pot();
      for (size_t s = 0; s < nd.commit.size(); ++s) {
        h.stacks.push_back(nd.behind[s]);
        h.committed.push_back(nd.commit[s] + nd.dead[s]);
      }
      if (nd.kind == McKind::kDecision) h.actions = nd.actions;
    } else {
      const TreeNode& tn = tnode(w, i);
      const nlhe::PostflopRoot& root = bp_->root(w.root);
      const McNode& fr = spot_.view->node(w.pre.back());
      h.kind = tn.kind == gs::NodeKind::kDecision ? api::NodeKind::kDecision
               : tn.kind == gs::NodeKind::kChance ? api::NodeKind::kChance
               : tn.kind == gs::NodeKind::kFold   ? api::NodeKind::kTerminalFold
                                                  : api::NodeKind::kTerminalShowdown;
      h.street = api::Street(street_index(tn.street) + 1);
      h.actor = actor_of(w, i);
      for (size_t b = 0; b < w.nboard[w.pj(i)]; ++b) h.board.push_back(w.board[b]);
      h.pot = root.pot + tn.commit[0] + tn.commit[1];
      for (size_t s = 0; s < fr.commit.size(); ++s) {
        const int64_t post = int(s) == root.oop ? tn.commit[0] : int(s) == root.ip ? tn.commit[1] : 0;
        h.stacks.push_back(fr.behind[s] - post);
        h.committed.push_back(fr.commit[s] + fr.dead[s] + post);
      }
      if (tn.kind == gs::NodeKind::kDecision)
        for (int a = 0; a < tn.num_children; ++a) h.actions.push_back(post_action(w.root, w.post[w.pj(i)], a));
    }
    if (is_decision(w, i)) {
      h.action_freq = action_freq(ev, i, reach(ev, i, actor_of(w, i)));
      if (i + 1 < w.size()) h.taken = taken(w, i);
    }
    if (line_freq) {
      double f = 1;
      for (size_t k = 0; k < i; ++k) {
        if (!is_decision(w, k)) continue;
        f *= action_freq(ev, k, reach(ev, k, actor_of(w, k)))[size_t(taken(w, k))];
      }
      h.line_freq = f;
    }
    return h;
  }
  const nlhe::PreflopGame& game() const { return engine_ ? engine_->game() : *value_game_; }
  ThreadPool* value_pool() { return engine_ ? &engine_->pool() : pool_.get(); }
  // MC19: the exact heads-up combo equities for values, heads-up games only (with more seats the folded seats'
  // cards are dead, which the table does not model: node_values ignores it there; review fix). A job uses the
  // table its build loaded or generated (logged there, not inside a value query); an opened file reads the
  // gs_equity cache on its first value query (a file read; nothing is generated on open, as for its leaf
  // equities). Null: showdowns on a sampled board (unbiased, noisier).
  const equity::HuComboTable* value_combo() {
    if (spot_.tree->seats() != 2) return nullptr;
    if (hu_combo_ || kind_ != Kind::kLoaded) return hu_combo_.get();
    if (!value_combo_tried_) {
      value_combo_tried_ = true;
      if (opts_.model == TerminalModel::kTrueGame && opts_.expected_showdown)
        value_combo_ = load_hu_combo("", false, {});
    }
    return value_combo_.get();
  }
  const nlhe::NodeValues& values_at(const Walk& w) {
    const std::string key = path_of(w, w.size() - 1);
    auto it = value_cache_.find(key);
    if (it != value_cache_.end()) return it->second;
    std::vector<int32_t> line;
    for (size_t i = 0; i < w.size(); ++i) line.push_back(int32_t(public_id(w, i)));
    const size_t nb = w.is_post(w.size() - 1) ? w.nboard[w.pj(w.size() - 1)] : 0;
    nlhe::ValueOptions vo;
    vo.max_deals = opts_.value_deals;
    vo.se_target = opts_.value_se_bb * double(spot_.tree->spot().bb);
    vo.max_seconds = opts_.value_seconds;
    vo.combo = value_combo();
    vo.reached_only = true;  // fill() shows present combos only
    nlhe::NodeValues nv = nlhe::node_values(game(), policy(), line, std::span<const Card>(w.board.data(), nb), vo,
                                            (engine_ ? opts_.trainer.seed : 1) + 104729, value_pool());
    return value_cache_.emplace(key, std::move(nv)).first->second;
  }

  void fill(LineEval& le, const NodeQuery& q, NodeView& v) {
    const Walk& w = le.w;
    const size_t last = w.size() - 1;
    const stub::McSpot& sp = spot_.view->spot();
    const int n = sp.n;
    const bool post = w.is_post(last);
    v.header = header(le, last, (q.fields & api::kLineFreq) != 0);
    for (int s = 0; s < n; ++s) v.seats.push_back({s, sp.ids[size_t(s)], sp.positions[size_t(s)]});
    v.resolved_path = path_of(w, last);
    v.iteration = iteration();
    v.values_iteration = values_iteration_;
    v.values_stale = values_iteration_ < v.iteration;
    v.values_estimated = true;  // sampled values (mccfr.md §7), for pushfold_exact too
    // UA1 (gui_contracts.md §4.15): the node's flags and the seats that play on. Postflop: the root's two seats,
    // bucket strategies, runouts through the turn and river deals (the facade bounds every flag by the
    // capabilities). A flop root: every seat still in, and what the root leads to.
    if (post) {
      const nlhe::PostflopRoot& root = bp_->root(w.root);
      v.live_seats = {int32_t(root.oop), int32_t(root.ip)};
      v.flags.abstracted = true;
      v.flags.runouts = true;
    } else if (const McNode& nd = spot_.view->node(w.pre.back()); nd.kind == McKind::kFlop) {
      for (int s = 0; s < n; ++s)
        if (!nd.folded[size_t(s)]) v.live_seats.push_back(s);
      api::detail::set_postflop(v.flags, flop_state(w.pre.back()));
    }
    // kCategories: per combo on the node's board (none before the flop: classify_into leaves both empty).
    if (q.fields & api::kCategories) classify_into(v.header.board, v.made_category, v.draw_flags);
    std::vector<float> rch(size_t(n) * kNumCombos);
    v.present.assign(size_t(n) * kNumCombos, 0);
    for (int s = 0; s < n; ++s) {
      const auto r = reach(le, last, s);
      std::copy(r.begin(), r.end(), rch.begin() + std::ptrdiff_t(s) * kNumCombos);
      for (int c = 0; c < kNumCombos; ++c) v.present[size_t(s) * kNumCombos + size_t(c)] = r[size_t(c)] > 0;
    }
    if (q.fields & api::kReach) v.reach = rch;
    // Range-level weights (nodeview.md §5): at a postflop node the two live seats' reach x matchups (UA1: the
    // heads-up definition, so their aggregates describe one joint distribution); elsewhere, and for folded seats,
    // reach alone (mccfr.md §7: no joint matchup weights multiway).
    std::vector<double> wgt(rch.begin(), rch.end());
    if (post) {
      std::vector<float> match(size_t(n) * kNumCombos, 0.f);
      const std::span<const Card> board(w.board.data(), w.nboard[w.pj(last)]);
      for (int k = 0; k < 2; ++k) {
        const int s = v.live_seats[size_t(k)], o = v.live_seats[size_t(1 - k)];
        const size_t so = size_t(s) * kNumCombos;
        board_matchups(board, std::span<const float, kNumCombos>(rch.data() + size_t(o) * kNumCombos, kNumCombos),
                       std::span<float, kNumCombos>(match.data() + so, kNumCombos));
        const auto& start = sp.weights[size_t(s)];
        for (int c = 0; c < kNumCombos; ++c) {
          if (!(start[size_t(c)] > 0)) match[so + size_t(c)] = 0.f;  // outside the seat's starting range
          wgt[so + size_t(c)] = double(rch[so + size_t(c)]) * match[so + size_t(c)];
        }
      }
      if (q.fields & api::kMatchups) v.matchups = std::move(match);
    }
    const int A = num_actions(w, last);
    const int actor = actor_of(w, last);
    std::vector<float> strat;
    if (A > 0) {
      strat = strat_at(le, last);
      for (int c = 0; c < kNumCombos; ++c)
        if (!v.present[size_t(actor) * kNumCombos + size_t(c)])
          for (int a = 0; a < A; ++a) strat[size_t(a) * kNumCombos + size_t(c)] = 0.f;
      if (q.fields & api::kStrategy) {
        v.strategy = strat;
        if (post) v.bucket = buckets_at(le, last);
      }
    }
    const bool want_values = values_iteration_ > 0 && (q.fields & (api::kValues | api::kActionValues)) != 0;
    std::vector<float> ev(size_t(n) * kNumCombos, 0.f), aev;
    if (want_values) {
      const nlhe::NodeValues& nv = values_at(w);
      const int C = nv.classes;
      const auto col = [&](int c) { return C == K ? hand_class_of_combo(c) : c; };
      // MC19: the standard errors with the values (no estimate at all: infinity, shown as uncertain).
      const auto se = [](double x) { return std::isfinite(x) ? float(x) : std::numeric_limits<float>::infinity(); };
      std::vector<float> ev_se(size_t(n) * kNumCombos, 0.f);
      for (int s = 0; s < n; ++s)
        for (int c = 0; c < kNumCombos; ++c) {
          const size_t i = size_t(s) * kNumCombos + size_t(c);
          if (!v.present[i]) continue;
          const double x = nv.ev[size_t(s * C + col(c))];
          ev[i] = std::isfinite(x) ? float(x) : 0.f;
          ev_se[i] = std::isfinite(x) ? se(nv.ev_se[size_t(s * C + col(c))]) : std::numeric_limits<float>::infinity();
        }
      if (q.fields & api::kValues) {
        v.ev = ev;
        v.ev_se = std::move(ev_se);
      }
      if (A > 0) {
        aev.assign(size_t(A) * kNumCombos, 0.f);
        std::vector<float> aev_se(size_t(A) * kNumCombos, 0.f);
        for (int a = 0; a < A; ++a)
          for (int c = 0; c < kNumCombos; ++c) {
            if (!v.present[size_t(actor) * kNumCombos + size_t(c)]) continue;
            const double x = nv.action_ev[size_t(a * C + col(c))];
            aev[size_t(a) * kNumCombos + size_t(c)] = std::isfinite(x) ? float(x) : 0.f;
            aev_se[size_t(a) * kNumCombos + size_t(c)] =
                std::isfinite(x) ? se(nv.action_se[size_t(a * C + col(c))]) : std::numeric_limits<float>::infinity();
          }
        if (q.fields & api::kActionValues) {
          v.action_ev = aev;
          v.action_ev_se = std::move(aev_se);
        }
      }
    }
    // UA1: the live seats' showdown equity at a postflop node (cached per node and strategy snapshot).
    const bool want_equity = post && (q.fields & api::kEquity) != 0;
    if (want_equity) {
      const std::array<std::vector<float>, 2>& eq = equity_at(w, rch, v.live_seats);
      v.equity.assign(size_t(n) * kNumCombos, 0.f);
      for (int k = 0; k < 2; ++k)
        std::copy(eq[size_t(k)].begin(), eq[size_t(k)].end(),
                  v.equity.begin() + std::ptrdiff_t(v.live_seats[size_t(k)]) * kNumCombos);
    }
    const double pot = double(v.header.pot);
    const bool fresh_eqr =
        want_equity && want_values && (q.fields & api::kValues) != 0 && !v.values_stale && pot > 0;
    if (fresh_eqr) {  // nodeview.md §5: ev / (equity x pot), 0 where the equity is 0
      v.eqr.assign(size_t(n) * kNumCombos, 0.f);
      for (size_t i = 0; i < v.eqr.size(); ++i)
        v.eqr[i] = v.equity[i] > 0 ? float(double(ev[i]) / (double(v.equity[i]) * pot)) : 0.f;
    }
    for (int s = 0; s < n; ++s) {
      double combos = 0, wsum = 0, evs = 0, eqs = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        const size_t i = size_t(s) * kNumCombos + size_t(c);
        combos += rch[i];
        wsum += wgt[i];
        evs += wgt[i] * ev[i];
        if (want_equity) eqs += wgt[i] * v.equity[i];
      }
      v.seat_combos.push_back(combos);
      if (want_values) v.seat_ev.push_back(wsum > 0 ? evs / wsum : 0);
      if (want_equity) v.seat_equity.push_back(wsum > 0 ? eqs / wsum : 0);
      if (fresh_eqr) v.seat_eqr.push_back(wsum > 0 && eqs > 0 ? evs / (eqs * pot) : 0);
    }
    if (A > 0) {
      const double tot = v.seat_combos[size_t(actor)];
      double wtot = 0;
      for (int c = 0; c < kNumCombos; ++c) wtot += wgt[size_t(actor) * kNumCombos + size_t(c)];
      for (int a = 0; a < A; ++a) {
        double cmb = 0, wcmb = 0, evsum = 0;
        for (int c = 0; c < kNumCombos; ++c) {
          const size_t i = size_t(actor) * kNumCombos + size_t(c);
          const double st = strat[size_t(a) * kNumCombos + size_t(c)];
          cmb += double(rch[i]) * st;
          wcmb += wgt[i] * st;
          if (!aev.empty()) evsum += wgt[i] * st * aev[size_t(a) * kNumCombos + size_t(c)];
        }
        v.action_combos.push_back(cmb);
        v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
        if (post) v.action_freq_real.push_back(wtot > 0 ? wcmb / wtot : 0);  // UA1: card-removal weighted
        if (want_values) v.action_ev_avg.push_back(wcmb > 0 ? evsum / wcmb : 0);
      }
    }
  }
  // UA1: the two live seats' showdown equity rows at a postflop node, against each other's reach, cached by
  // path for the current strategy snapshot (a flop node sweeps 1,176 runouts: tens of milliseconds).
  const std::array<std::vector<float>, 2>& equity_at(const Walk& w, const std::vector<float>& rch,
                                                     const api::I32Vec& live) {
    const std::string key = path_of(w, w.size() - 1);
    if (equity_iteration_ != iteration() || equity_cache_.size() >= 1024) {
      equity_cache_.clear();
      equity_iteration_ = iteration();
    }
    auto it = equity_cache_.find(key);
    if (it != equity_cache_.end()) return it->second;
    std::array<std::vector<float>, 2> eq;
    const std::span<const Card> board(w.board.data(), w.nboard[w.pj(w.size() - 1)]);
    for (int k = 0; k < 2; ++k) {
      eq[size_t(k)].assign(kNumCombos, 0.f);
      const size_t o = size_t(live[size_t(1 - k)]) * kNumCombos;
      showdown_equity(board, std::span<const float, kNumCombos>(rch.data() + o, kNumCombos),
                      std::span<float, kNumCombos>(eq[size_t(k)].data(), kNumCombos));
    }
    return equity_cache_.emplace(key, std::move(eq)).first->second;
  }

  // summary/preflop (gsol_format.md §8.3): per decision node path, actor, action tokens, range action_freq and
  // the actor's combos (reach-weighted, card removal between seats ignored, as line_freq).
  std::string summary_preflop(const std::vector<double>& prof) {
    const McTree& v = *spot_.view;
    const int n = v.spot().n;
    json nodes = json::array();
    // Depth-first with each seat's reach per combo on a stack.
    struct Item {
      int32_t id;
      std::vector<std::vector<float>> reach;
    };
    std::vector<std::vector<float>> r0;
    for (int s = 0; s < n; ++s) r0.emplace_back(v.spot().weights[size_t(s)].begin(), v.spot().weights[size_t(s)].end());
    std::vector<Item> stack;
    stack.push_back({0, std::move(r0)});
    std::vector<std::pair<int32_t, json>> out;
    while (!stack.empty()) {
      Item it = std::move(stack.back());
      stack.pop_back();
      const McNode& nd = v.node(it.id);
      if (nd.kind != McKind::kDecision) continue;
      const rules::Node& rn = spot_.tree->node(it.id);
      const size_t k = nd.actions.size();
      const double* base = prof.data() + size_t(K) * size_t(spot_.tree->action_offset(rn.decision));
      const std::vector<float>& ra = it.reach[size_t(nd.actor)];
      std::vector<double> f(k, 0.0);
      double tot = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        if (ra[size_t(c)] <= 0) continue;
        const double* row = base + size_t(hand_class_of_combo(c)) * k;
        for (size_t a = 0; a < k; ++a) f[a] += double(ra[size_t(c)]) * row[a];
        tot += ra[size_t(c)];
      }
      json acts = json::array(), freq = json::array();
      for (size_t a = 0; a < k; ++a) {
        acts.push_back(nd.actions[a].token);
        freq.push_back(tot > 0 ? f[a] / tot : 0.0);
      }
      out.emplace_back(it.id, json{{"path", nd.path},
                                   {"actor", v.spot().ids[size_t(nd.actor)]},
                                   {"actions", acts},
                                   {"action_freq", freq},
                                   {"seat_combos", tot}});
      for (size_t a = k; a-- > 0;) {
        Item child{nd.children[a], it.reach};
        std::vector<float>& rc = child.reach[size_t(nd.actor)];
        for (int c = 0; c < kNumCombos; ++c)
          if (rc[size_t(c)] > 0) rc[size_t(c)] *= float(base[size_t(hand_class_of_combo(c)) * k + a]);
        stack.push_back(std::move(child));
      }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& x : out) nodes.push_back(std::move(x.second));
    return json{{"schema", "gs.summary.preflop/1"}, {"unit", "range frequency; combos of 1326"}, {"nodes", nodes}}
        .dump();
  }

  Kind kind_;
  Spot spot_;
  Options opts_;
  api::Performance perf_ = api::Performance::kBalanced;
  uint64_t memory_ = 0;
  std::shared_ptr<const pushfold::ClassTables> tables_;
  std::shared_ptr<const equity::HuComboTable> hu_combo_;
  std::shared_ptr<const equity::HuComboTable> value_combo_;  // MC19: an opened heads-up file's values (value_combo())
  bool value_combo_tried_ = false;
  std::shared_ptr<const nlhe::LeafEquity> leaf_;  // MC8: EQR leaves
  std::unique_ptr<nlhe::Engine> engine_;
  std::unique_ptr<ThreadPool> pool_;  // pushfold_exact and loaded solutions
  std::unique_ptr<pushfold::ClassGame> cg_;
  std::unique_ptr<pushfold::Solver> pf_;
  std::unique_ptr<nlhe::PreflopGame> value_game_;
  std::vector<double> profile_;
  uint64_t profile_key_ = 0;
  bool profile_valid_ = false;
  uint32_t values_iteration_ = 0;
  std::map<std::string, nlhe::NodeValues> value_cache_;  // by canonical path
  // UA1: the live seats' equity rows per postflop node (canonical path), for the strategy at equity_iteration_
  std::map<std::string, std::array<std::vector<float>, 2>> equity_cache_;
  uint32_t equity_iteration_ = 0;
  // MC10
  std::shared_ptr<const nlhe::Blueprint> bp_;
  std::shared_ptr<const nlhe::Bucketing> bk_;
  std::string abs_json_;
  std::vector<std::vector<std::array<int32_t, 2>>> street_base_;  // per template node: street-start commits
  std::unique_ptr<FilePostflopPolicy> loaded_post_;
  std::string missing_abs_;  // a loaded blueprint whose abstraction is not at hand: the message
  std::string no_values_;    // a loaded file without values (missing abstraction or leaf equities): why
  MetricVec last_metrics_;
  std::vector<double> ev_se_mbb_;  // sampled ev_seat<s>: the standard errors of the last measure() (mbb)
  std::string parent_id_;
  std::string locks_json_;  // MC18: the gs.locks/1 document in effect (normalized; "" = none)
  // loaded
  std::unique_ptr<PreflopFile> loaded_file_;
  std::vector<double> loaded_profile_;
  std::string loaded_engine_, loaded_mode_, loaded_provenance_, loaded_summary_root_, loaded_state_, loaded_id_;
  std::string loaded_locks_;  // the file's `locks` section
  uint32_t loaded_iteration_ = 0;
};

}  // namespace

api::EngineInfo nlhe_mccfr_info() {
  api::EngineInfo e;  // the contract's EngineInfo (mccfr.md §7; the stub's), now real
  e.id = kNlheMccfrId;
  e.name = "NLHE MCCFR (2-10 seats)";
  e.version = "0.6.0";
  e.caps.exact_values = false;
  e.caps.exploitability = false;
  // MC18: the lock calls (check_locks / apply_locks / clear_locks / get_locks) work on live jobs at preflop
  // decisions (hand classes; not blueprint postflop nodes), but the capability stays unadvertised until the GUI
  // part of MC18 lands (after UA1 / UA3; mc18.md §6-7): the app keys its lock editor, the grid's Lock Strategy
  // entry and the save sheet's wording on it, and has no seat-aware preflop editor yet.
  e.caps.node_locking = false;
  e.caps.tree_editing = false;
  e.caps.resumable = true;
  e.caps.isomorphism = true;  // 169 preflop classes, lossless
  e.caps.runouts = false;
  e.caps.multiway = true;
  e.caps.preflop = true;
  e.caps.max_seats = 10;
  e.caps.save_modes = save_bit(SaveMode::kFull) | save_bit(SaveMode::kStandard) | save_bit(SaveMode::kPreflopOnly);
  e.caps.card_abstraction = true;  // MC10: a blueprint's postflop is bucketed (instances: only with postflop)
  e.caps.sampled = true;
  e.metrics.push_back({"avg_pos_regret_mbb", "Average positive regret", "mbb/hand", true});
  e.metrics.push_back({"samples", "Traversals", "", false});
  e.metrics.push_back({"pruned_pct", "Pruned actions", "%", true});
  e.metrics.push_back({"nashconv_mbb", "NashConv (exact games only)", "mbb/hand", true});
  // MC18: with locks, on exact games (2-3 seats): each seat's best-response gain in the locked game.
  for (int s = 0; s < pushfold::kMaxExactSeats; ++s)
    e.metrics.push_back({"gain_pct_seat" + std::to_string(s), "Best-response gain seat " + std::to_string(s), "% pot", true});
  for (int s = 0; s < 10; ++s)
    e.metrics.push_back({"ev_seat" + std::to_string(s), "EV seat " + std::to_string(s) + " (estimate)", "mbb/hand", false});
  e.primary_metric = "avg_pos_regret_mbb";
  e.options_schema_json = kMccfrOptionsSchema;
  return e;
}

api::EngineInfo pushfold_exact_info() {
  api::EngineInfo e;
  e.id = kPushfoldExactId;
  e.name = "Push/fold exact (2-3 seats)";
  e.version = "0.6.0";
  e.caps.exact_values = true;
  e.caps.exploitability = true;
  e.caps.node_locking = false;
  e.caps.tree_editing = false;
  e.caps.resumable = false;
  e.caps.isomorphism = true;
  e.caps.runouts = false;
  e.caps.multiway = true;
  e.caps.preflop = true;
  e.caps.max_seats = 3;
  e.caps.save_modes = save_bit(SaveMode::kStandard) | save_bit(SaveMode::kPreflopOnly);
  e.caps.card_abstraction = false;
  e.caps.sampled = false;
  e.metrics.push_back({"nashconv_mbb", "NashConv", "mbb/hand", true});
  add_common_metrics(e);
  e.primary_metric = "nashconv_mbb";
  e.options_schema_json = kPushfoldOptionsSchema;
  return e;
}

std::unique_ptr<session::SolveBackend> make_mccfr_backend() { return std::make_unique<PreflopBackend>(Kind::kMccfr); }
std::unique_ptr<session::SolveBackend> make_pushfold_backend() {
  return std::make_unique<PreflopBackend>(Kind::kPushfold);
}

bool set_open_value_options(const std::string& json_text) {
  Options o;
  if (!json_text.empty()) {
    const json j = json::parse(json_text, nullptr, false);
    if (!j.is_object()) return false;
    try {
      check_keys(j, {"value_deals", "value_se_bb", "value_seconds"}, "");
      parse_value_options(j, o);
    } catch (const std::exception&) {
      return false;
    }
  }
  std::lock_guard lk(g_open_values_mu);
  g_open_values = std::move(o);
  return true;
}

std::unique_ptr<session::SolveBackend> open_preflop_solution(const std::string& path, api::Status& out,
                                                             const std::string& abstraction_file) {
  out = {};
  try {
    auto b = std::make_unique<PreflopBackend>(Kind::kLoaded);
    b->load(path, abstraction_file);
    return b;
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "out of memory opening " + path, ""};
  } catch (const solfile::FormatError& e) {
    out = {Code::kFormat, e.what(), ""};
  } catch (const std::exception& e) {
    out = {Code::kIo, e.what(), ""};
  }
  return nullptr;
}

bool is_pfref_file(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  char buf[10] = {};
  const size_t n = std::fread(buf, 1, sizeof buf, f);
  std::fclose(f);
  return n == sizeof buf && std::string(buf, sizeof buf) == "gs.pfref/1";
}

std::unique_ptr<session::SolveBackend> open_pfref_solution(const std::string& path, api::Status& out) {
  out = {};
  try {
    auto b = std::make_unique<PreflopBackend>(Kind::kLoaded);
    b->load_pfref(path);
    return b;
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "out of memory opening " + path, ""};
  } catch (const solfile::FormatError& e) {
    out = {Code::kFormat, e.what(), ""};
  } catch (const std::exception& e) {
    out = {Code::kFormat, e.what(), ""};
  }
  return nullptr;
}

uint64_t preflop_open_bytes(const std::string& path) {
  const PreflopFile f = read_preflop_header(path);
  const json h = json::parse(f.info.header_text);
  // The profile (8 bytes per infoset-action) is what a loaded solution holds; the actions are not in the
  // header, so bound them by the strategy section (k - 1 f32 per class per node: at most 2 x 4 bytes per
  // infoset-action of the profile, which needs 8).
  const solfile::SectionRef* s = f.info.find("strategy/preflop");
  uint64_t bytes = s ? 4 * s->length + (uint64_t(1) << 20) : (uint64_t(1) << 20);
  if (f.blueprint) {  // MC10: the postflop strategy (f32 as stored; zstd keeps it near its raw size) and the tables
    for (const char* name : {"strategy/flop/buckets", "strategy/turn/buckets", "strategy/river/buckets"})
      if (const solfile::SectionRef* p = f.info.find(name)) bytes += 2 * p->length;
    std::array<uint32_t, 3> syn{};
    if (!nlhe::Bucketing::parse_synthetic(f.abstraction_fingerprint, syn))
      for (int n = 3; n <= 5; ++n) bytes += 2 * hand_indexer(n).total_classes();
  }
  return bytes;
}

bool abstraction_available(const std::string& header_json, const std::string& solution_path) {
  const json h = json::parse(header_json, nullptr, false);
  if (!h.is_object() || !h.contains("abstraction") || !h["abstraction"].is_object()) return true;
  const json& ab = h["abstraction"];
  const std::string fp = ab.value("fingerprint", ""), hint = hint_near(ab.value("file_hint", ""), solution_path);
  std::array<uint32_t, 3> syn{};
  if (nlhe::Bucketing::parse_synthetic(fp, syn)) return true;
  if (!hint.empty() && std::filesystem::is_regular_file(hint)) return true;
  try {
    return std::filesystem::exists(cardabs::cache_path(cardabs::normalize_fingerprint(fp)));
  } catch (const std::exception&) {
    return false;
  }
}

api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& o) {
  api::Estimate est;
  const spot::CheckResult r = spot::check_preflop(spot_json);
  if (const api::Diagnostic* e = r.first_error()) {
    est.status = {r.legacy ? Code::kFormat : Code::kInvalidArgument, e->message, e->pointer};
    return est;
  }
  const rules::CompileResult cr = rules::compile_json(r.normalized_json);
  const rules::TreeCounts& c = cr.tree.counts();
  // The engine options as the build parses them (a spot document's engine.options included), so `isolver
  // check` reports what `isolver solve` would refuse.
  Options opts;
  try {
    opts = parse_options(o.engine_json, o.engine_id == kPushfoldExactId, c.flop_roots > 0);
  } catch (const std::exception& e) {
    est.status = {Code::kInvalidArgument, e.what(), "/engine/options"};
    return est;
  }
  int64_t post_roots = 0;
  for (int32_t id = 0; id < int32_t(cr.tree.size()); ++id)
    if (cr.tree.node(id).kind == rules::NodeKind::kFlopRoot && cr.tree.node(id).postflop >= 0) ++post_roots;
  est.streets.push_back({api::Street::kPreflop, c.decisions, 0});
  json post = nullptr;
  if (o.engine_id == kPushfoldExactId) {
    est.bytes = uint64_t(K) * uint64_t(c.actions) * 8 * 3;
    if ((c.flop_roots > 0 && cr.tree.seats() > 2) || cr.tree.seats() > pushfold::kMaxExactSeats)
      est.warnings.push_back("pushfold_exact solves 2-3 seat trees without flop roots (heads-up: flop roots as leaves) only");
    else if (post_roots > 0)
      est.warnings.push_back(std::to_string(post_roots) +
                             " flop roots have a tree.postflop tree: pushfold_exact values flop roots as leaves only "
                             "(the build refuses this spot; use nlhe_mccfr with a card abstraction)");
    if (cr.tree.seats() == 3) est.bytes += uint64_t(3) * 169 * 169 * 169 * 8;  // the three-way tensors
  } else {
    uint64_t bytes = 0;
    for (int32_t id : cr.tree.decision_nodes())
      bytes += uint64_t(K) * mccfr::infoset_stride(cr.tree.node(id).num_edges);
    if (post_roots > 0 && abstraction_chosen(opts)) {
      // MC10: node x bucket infosets of the postflop subtrees (preflop_scope.md §2.4), plus the bucket tables.
      try {
        const nlhe::Blueprint bp(cr.tree, r.normalized_json);
        std::array<int64_t, 3> dec{}, entries{};
        uint64_t post_bytes = 0;
        for (int ri = 0; ri < int(bp.roots().size()); ++ri) {
          const ActionTree& at = bp.tree_of(ri);
          for (uint32_t i = 0; i < at.size(); ++i) {
            const TreeNode& tn = at.node(i);
            if (tn.kind != gs::NodeKind::kDecision) continue;
            const int slot = street_index(tn.street);
            ++dec[size_t(slot)];
            entries[size_t(slot)] += int64_t(opts.buckets[size_t(slot)]) * tn.num_children;
            post_bytes += uint64_t(opts.buckets[size_t(slot)]) * mccfr::infoset_stride(tn.num_children);
          }
        }
        const api::Street streets[3] = {api::Street::kFlop, api::Street::kTurn, api::Street::kRiver};
        for (int slot = 0; slot < 3; ++slot) est.streets.push_back({streets[slot], dec[size_t(slot)], 0});
        bytes += post_bytes;
        std::array<uint32_t, 3> syn{};
        if (!nlhe::Bucketing::parse_synthetic(opts.abs_fingerprint, syn))  // the gs.abs/1 tables: u16 per class
          for (int n = 3; n <= 5; ++n) bytes += 2 * hand_indexer(n).total_classes();
        post = {{"roots", bp.counts().roots},
                {"templates", bp.counts().templates},
                {"nodes", bp.counts().nodes},
                {"decisions", {dec[0], dec[1], dec[2]}},
                {"actions", {bp.counts().actions[0], bp.counts().actions[1], bp.counts().actions[2]}},
                {"buckets", {opts.buckets[0], opts.buckets[1], opts.buckets[2]}},
                {"infoset_actions", {entries[0], entries[1], entries[2]}},
                {"store_bytes", post_bytes}};
      } catch (const std::exception& e) {
        est.status = {Code::kInvalidArgument, e.what(), "/tree/postflop"};
        return est;
      }
    }
    est.bytes = bytes;
    const bool eqr = cr.tree.spot().leaf.kind == rules::LeafKind::kEqr;
    if (c.flop_roots > post_roots || (post_roots > 0 && !abstraction_chosen(opts)))
      est.warnings.push_back(std::to_string(abstraction_chosen(opts) ? c.flop_roots - post_roots : c.flop_roots) +
                             (eqr ? " flop roots are EQR leaves (each pot split by realization factor x class equity)"
                                  : " flop roots are equity leaves (the pot is shown down on the dealt board)") +
                             (post_roots > 0 && !abstraction_chosen(opts)
                                  ? std::string(": no card abstraction chosen (engine option abstraction.fingerprint)")
                                  : std::string(": no tree.postflop entry matches them")));
  }
  est.bytes_available = platform::available_memory_bytes();
  est.fits_ram = est.bytes < uint64_t(0.7 * double(est.bytes_available));
  json d = {{"seats", cr.tree.seats()}, {"decisions", c.decisions}, {"actions", c.actions},
            {"flop_roots", c.flop_roots}, {"allin_terminals", c.allin_terminals}, {"fold_terminals", c.fold_terminals}};
  if (!post.is_null()) d["postflop"] = post;
  est.details_json = d.dump();
  return est;
}

}  // namespace gs::mccfr_engine
