// nlhe_mccfr and pushfold_exact behind gs::api (MC6): see preflop_backend.hpp.
#include "mccfr_engine/preflop_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/mccfr/store.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/pushfold/pfref.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/preflop_solution.hpp"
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
    R"J("value_deals":{"type":"integer","minimum":1,"default":65536,"description":"deals per sampled node-value query"},)J"
    R"J("metric_deals":{"type":"integer","minimum":1,"default":65536,"description":"deals per sampled ev_seat estimate (the standard errors are saved with it)"},)J"
    R"J("showdown":{"enum":["expected","dealt"],"default":"expected","description":"heads-up all-in showdowns and equity leaves: the exact expectation over boards (combo equity) or the dealt board"},)J"
    R"J("tables_dir":{"type":"string","description":"directory with the equity tables (default: the gs_equity cache)"}}})J";

const char* kPushfoldOptionsSchema =
    R"J({"$schema":"https://json-schema.org/draft/2020-12/schema","title":"pushfold_exact engine options",)J"
    R"J("type":"object","additionalProperties":false,"properties":{)J"
    R"J("algorithm":{"enum":["dcfr","cfr+"],"default":"dcfr"},"alpha":{"type":"number","default":1.5},)J"
    R"J("beta":{"type":"number","default":0},"gamma":{"type":"number","default":2},)J"
    R"J("terminal_model":{"enum":["true_game","independent_classes"],"default":"true_game"},)J"
    R"J("value_deals":{"type":"integer","minimum":1,"default":65536},)J"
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
  int64_t value_deals = 1 << 16, metric_deals = 1 << 16;
  std::string tables_dir;
  bool expected_showdown = true;  // nlhe_game.hpp: heads-up showdowns in expectation
  std::string resume_file;
  pushfold::SolveOptions pf;
  json given = json::object();  // the options as given (provenance; a resume starts from them)
};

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
    check_keys(j, {"algorithm", "alpha", "beta", "gamma", "terminal_model", "value_deals", "tables_dir"}, "");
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
    if (j.contains("value_deals")) o.value_deals = get_int(j, "value_deals", 1, "");
    if (j.contains("tables_dir")) o.tables_dir = j["tables_dir"].get<std::string>();
    return o;
  }
  check_keys(j,
             {"mode", "seed", "batch", "traversals_per_iteration", "discount", "average", "pruning", "buckets",
              "abstraction", "precision", "terminal_model", "checkpoint_every_s", "checkpoint_file", "value_deals",
              "metric_deals", "tables_dir", "showdown"},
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
  if (j.contains("pruning")) {
    const json& p = j["pruning"];
    if (!(p.is_boolean() && !p.get<bool>()) && !(p.is_object() && p.empty()))
      throw std::invalid_argument("engine options: pruning is postflop-only and comes with MC10");
  }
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
  if (j.contains("value_deals")) o.value_deals = get_int(j, "value_deals", 1, "");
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

json state_to_json(const mccfr::TrainerState& s) {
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
                                                                           : "per_node"}};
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
    char buf[320];
    std::snprintf(buf, sizeof buf,
                  "Building tree... %d seats: %lld decision nodes, %lld actions, %lld fold / %lld all-in terminals, "
                  "%lld flop roots (equity leaves)",
                  t.seats(), (long long)c.decisions, (long long)c.actions, (long long)c.fold_terminals,
                  (long long)c.allin_terminals, (long long)c.flop_roots);
    log(buf);
    const int threads = req.options.threads > 0 ? req.options.threads : default_thread_count();
    perf_ = req.options.perf;
    set_phase("allocating");
    // The exact evaluator: push/fold (no flop root), 2-3 seats, full ranges, no rake.
    const bool exact_game = !flop && t.seats() <= pushfold::kMaxExactSeats && spot_.full_ranges &&
                            !spot_.settings.rake.raked();
    if (t.seats() == 2 && opts_.model == TerminalModel::kTrueGame && opts_.expected_showdown)
      hu_combo_ = load_hu_combo(opts_.tables_dir, true, log);
    if (kind_ == Kind::kPushfold) {
      if (!exact_game)
        throw std::invalid_argument(
            "pushfold_exact solves 2-3 seat trees without flop roots, full ranges and no rake exactly");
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
      memory_ = engine_->store_bytes() + tables_bytes();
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
          verify_tree(*resume, engine_->tree());
          std::vector<float> r;
          std::vector<double> a;
          read_state(*resume, engine_->tree(), r, a);
          engine_->restore(state_from_json(json::parse(resume->state_json)), r, a);
        } catch (const solfile::FormatError& e) {
          throw BuildError(Code::kFormat, e.what());
        } catch (const std::invalid_argument& e) {
          throw BuildError(Code::kUnsupported, e.what());
        }
        parent_id_ = json::parse(resume->info.header_text).value("solution_id", "");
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
    if (kind_ == Kind::kLoaded) {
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
      m.push_back({"pruned_pct", 0.0, it});
    }
    if (cg_) {
      const pushfold::Evaluation e = pushfold::evaluate_exact(*cg_, prof, engine_ ? &engine_->pool() : pool_.get());
      m.push_back({"nashconv_mbb", e.nash_conv_bb * 1000.0, it});
      for (int s = 0; s < n; ++s) ev[size_t(s)] = e.value_bb[size_t(s)] * 1000.0;
    } else if (engine_) {
      const auto rv = nlhe::root_values(engine_->game(), prof, opts_.metric_deals, opts_.trainer.seed + 7919,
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

  // ---- Queries
  PathResolution resolve(const std::string& path) override {
    PathResolution r;
    const auto ids = spot_.view->walk(path, r.status);
    if (ids.empty()) return r;
    r.display_path = r.resolved_path = spot_.view->node(ids.back()).path;
    return r;
  }
  LineResult line(const std::string& path) override {
    LineResult r;
    const auto ids = spot_.view->walk(path, r.status);
    for (size_t i = 0; i < ids.size(); ++i) r.nodes.push_back(header(ids, i, false));
    return r;
  }
  NodeView node(const NodeQuery& q) override {
    NodeView v;
    const auto ids = spot_.view->walk(q.path, v.status);
    if (ids.empty()) return v;
    fill(ids, q, v);
    return v;
  }
  NavResult navigate(const NodeQuery& q) override {
    NavResult r;
    const auto ids = spot_.view->walk(q.path, r.status);
    if (ids.empty()) return r;
    if (q.with_line)
      for (size_t i = 0; i < ids.size(); ++i) r.line.push_back(header(ids, i, (q.fields & api::kLineFreq) != 0));
    fill(ids, q, r.node);
    return r;
  }
  ChanceView chance(const std::string& path) override {
    ChanceView v;
    const auto ids = spot_.view->walk(path, v.status);
    if (ids.empty()) return v;
    const McNode& nd = spot_.view->node(ids.back());
    v.path = nd.path;
    if (nd.kind != McKind::kFlop) {
      v.status = {Code::kInvalidArgument, "not a chance node", v.path};
      return v;
    }
    v.street = api::Street::kFlop;
    v.cards_per_deal = 3;
    for (int c = 0; c < 52; ++c) v.cards.push_back({c, api::CardState::kDealt, c});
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
    const auto ids = spot_.view->walk(p, out);
    return ids.empty() ? std::string() : spot_.view->node(ids.back()).path;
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
      std::vector<float> regrets;
      std::vector<double> averages;
      std::string raw_r, raw_a;
      if (m == "full") {
        if (kind_ == Kind::kLoaded) {
          in.state_json = loaded_state_;
          raw_r = raw_section(*loaded_file_, "state/regrets");
          raw_a = raw_section(*loaded_file_, "state/averages");
          in.raw_regrets = &raw_r;
          in.raw_averages = &raw_a;
        } else {
          engine_->export_tables(regrets, averages);
          in.regrets = regrets;
          in.averages = averages;
          in.state_json = state_to_json(engine_->state()).dump();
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
  void load(const std::string& path) {
    loaded_file_ = std::make_unique<PreflopFile>(read_preflop_header(path));
    const PreflopFile& f = *loaded_file_;
    try {
      spot_ = load_spot(f.spot_json);
    } catch (const std::exception& e) {
      throw solfile::FormatError(std::string("gs.sol: the stored spot does not compile: ") + e.what());
    }
    verify_tree(f, *spot_.tree);
    if (spot_.normalized != f.spot_json) throw solfile::FormatError("gs.sol: the stored spot is not normalized");
    loaded_profile_ = read_profile(f, *spot_.tree);
    loaded_engine_ = f.engine;
    loaded_mode_ = f.save_mode;
    loaded_provenance_ = f.provenance_json;
    loaded_summary_root_ = f.summary_root_json;
    loaded_state_ = f.state_json;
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
    opts_.value_deals = 1 << 16;
    if (spot_.tree->seats() == 2 && opts_.model == TerminalModel::kTrueGame && prov.is_object() &&
        prov.value("showdown", "dealt") == "expected")
      hu_combo_ = load_hu_combo("", false, {});
    pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{0, 0, ThreadQos::kUserInitiated});
    value_game_ = std::make_unique<nlhe::PreflopGame>(*spot_.tree, game_settings());
    memory_ = uint64_t(loaded_profile_.size()) * 8;
    values_iteration_ = std::max<uint32_t>(1, loaded_iteration_);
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
    opts_.value_deals = 1 << 16;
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
    return g;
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
    p["leaf_model"] = "equity";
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
  void strategy(const McNode& nd, int32_t id, int cls, std::vector<float>& out) {
    const rules::Node& rn = spot_.tree->node(id);
    const size_t k = nd.actions.size();
    out.resize(k);
    const std::vector<double>& p = profile();
    const double* row = p.data() + size_t(K) * size_t(spot_.tree->action_offset(rn.decision)) + size_t(cls) * k;
    for (size_t a = 0; a < k; ++a) out[a] = float(row[a]);
  }
  static const std::vector<int>& class_combos(int cls) {
    static const std::vector<std::vector<int>> t = [] {
      std::vector<std::vector<int>> v(K);
      for (int c = 0; c < kNumCombos; ++c) v[size_t(hand_class_of_combo(c))].push_back(c);
      return v;
    }();
    return t[size_t(cls)];
  }
  std::vector<float> reach(const std::vector<int32_t>& ids, size_t upto, int seat) {
    const auto& w = spot_.view->spot().weights[size_t(seat)];
    std::vector<float> r(w.begin(), w.end());
    std::vector<float> s;
    for (size_t i = 0; i < upto; ++i) {
      const McNode& nd = spot_.view->node(ids[i]);
      if (nd.kind != McKind::kDecision || nd.actor != seat) continue;
      const int taken = spot_.view->node(ids[i + 1]).index_in_parent;
      for (int cls = 0; cls < K; ++cls) {
        strategy(nd, ids[i], cls, s);
        for (int c : class_combos(cls)) r[size_t(c)] *= s[size_t(taken)];
      }
    }
    return r;
  }
  std::vector<double> action_freq(const McNode& nd, int32_t id, const std::vector<float>& r) {
    std::vector<double> f(nd.actions.size(), 0.0);
    double tot = 0;
    std::vector<float> s;
    for (int cls = 0; cls < K; ++cls) {
      double w = 0;
      for (int c : class_combos(cls)) w += r[size_t(c)];
      if (w == 0) continue;
      strategy(nd, id, cls, s);
      for (size_t a = 0; a < f.size(); ++a) f[a] += w * s[a];
      tot += w;
    }
    for (double& x : f) x = tot > 0 ? x / tot : 0;
    return f;
  }
  NodeHeader header(const std::vector<int32_t>& ids, size_t i, bool line_freq) {
    const McNode& nd = spot_.view->node(ids[i]);
    NodeHeader h;
    h.path = nd.path;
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
    if (nd.kind == McKind::kDecision) {
      h.actions = nd.actions;
      h.action_freq = action_freq(nd, ids[i], reach(ids, i, nd.actor));
      if (i + 1 < ids.size()) h.taken = spot_.view->node(ids[i + 1]).index_in_parent;
    }
    if (line_freq) {
      double f = 1;
      for (size_t k = 0; k < i; ++k) {
        const McNode& p = spot_.view->node(ids[k]);
        f *= action_freq(p, ids[k], reach(ids, k, p.actor))[size_t(spot_.view->node(ids[k + 1]).index_in_parent)];
      }
      h.line_freq = f;
    }
    return h;
  }
  const nlhe::PreflopGame& game() const { return engine_ ? engine_->game() : *value_game_; }
  ThreadPool* value_pool() { return engine_ ? &engine_->pool() : pool_.get(); }
  const nlhe::NodeValues& values_at(const std::vector<int32_t>& ids) {
    auto it = value_cache_.find(ids.back());
    if (it != value_cache_.end()) return it->second;
    const std::vector<double>& prof = profile();
    nlhe::NodeValues nv = nlhe::node_values(game(), prof, ids, opts_.value_deals,
                                            (engine_ ? opts_.trainer.seed : 1) + 104729, value_pool());
    return value_cache_.emplace(ids.back(), std::move(nv)).first->second;
  }

  void fill(const std::vector<int32_t>& ids, const NodeQuery& q, NodeView& v) {
    const size_t last = ids.size() - 1;
    const McNode& nd = spot_.view->node(ids[last]);
    const stub::McSpot& sp = spot_.view->spot();
    const int n = sp.n;
    v.header = header(ids, last, (q.fields & api::kLineFreq) != 0);
    for (int s = 0; s < n; ++s) v.seats.push_back({s, sp.ids[size_t(s)], sp.positions[size_t(s)]});
    v.resolved_path = nd.path;
    v.iteration = iteration();
    v.values_iteration = values_iteration_;
    v.values_stale = values_iteration_ < v.iteration;
    v.values_estimated = true;  // sampled values (mccfr.md §7), for pushfold_exact too
    std::vector<float> rch(size_t(n) * kNumCombos);
    v.present.assign(size_t(n) * kNumCombos, 0);
    for (int s = 0; s < n; ++s) {
      const auto r = reach(ids, last, s);
      std::copy(r.begin(), r.end(), rch.begin() + std::ptrdiff_t(s) * kNumCombos);
      for (int c = 0; c < kNumCombos; ++c) v.present[size_t(s) * kNumCombos + size_t(c)] = r[size_t(c)] > 0;
    }
    if (q.fields & api::kReach) v.reach = rch;
    const int A = int(nd.actions.size());
    std::vector<float> strat;
    if (A > 0) {
      strat.assign(size_t(A) * kNumCombos, 0.f);
      std::vector<float> s;
      for (int cls = 0; cls < K; ++cls) {
        strategy(nd, ids[last], cls, s);
        for (int c : class_combos(cls))
          if (v.present[size_t(nd.actor) * kNumCombos + size_t(c)])
            for (int a = 0; a < A; ++a) strat[size_t(a) * kNumCombos + size_t(c)] = s[size_t(a)];
      }
      if (q.fields & api::kStrategy) v.strategy = strat;
    }
    const bool want_values = values_iteration_ > 0 && (q.fields & (api::kValues | api::kActionValues)) != 0;
    std::vector<float> ev(size_t(n) * kNumCombos, 0.f), aev;
    if (want_values) {
      const nlhe::NodeValues& nv = values_at(ids);
      for (int s = 0; s < n; ++s)
        for (int c = 0; c < kNumCombos; ++c) {
          const size_t i = size_t(s) * kNumCombos + size_t(c);
          if (!v.present[i]) continue;
          const double x = nv.ev[size_t(s * K + hand_class_of_combo(c))];
          ev[i] = std::isfinite(x) ? float(x) : 0.f;
        }
      if (q.fields & api::kValues) v.ev = ev;
      if (A > 0) {
        aev.assign(size_t(A) * kNumCombos, 0.f);
        for (int a = 0; a < A; ++a)
          for (int c = 0; c < kNumCombos; ++c) {
            if (!v.present[size_t(nd.actor) * kNumCombos + size_t(c)]) continue;
            const double x = nv.action_ev[size_t(a * K + hand_class_of_combo(c))];
            aev[size_t(a) * kNumCombos + size_t(c)] = std::isfinite(x) ? float(x) : 0.f;
          }
        if (q.fields & api::kActionValues) v.action_ev = aev;
      }
    }
    for (int s = 0; s < n; ++s) {
      double combos = 0, evs = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        const size_t i = size_t(s) * kNumCombos + size_t(c);
        combos += rch[i];
        evs += double(rch[i]) * ev[i];
      }
      v.seat_combos.push_back(combos);
      if (want_values) v.seat_ev.push_back(combos > 0 ? evs / combos : 0);
    }
    if (A > 0) {
      const double tot = v.seat_combos[size_t(nd.actor)];
      for (int a = 0; a < A; ++a) {
        double cmb = 0, evsum = 0;
        for (int c = 0; c < kNumCombos; ++c) {
          const size_t i = size_t(nd.actor) * kNumCombos + size_t(c);
          const double w = double(rch[i]) * strat[size_t(a) * kNumCombos + size_t(c)];
          cmb += w;
          if (!aev.empty()) evsum += w * aev[size_t(a) * kNumCombos + size_t(c)];
        }
        v.action_combos.push_back(cmb);
        v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
        if (want_values) v.action_ev_avg.push_back(cmb > 0 ? evsum / cmb : 0);
      }
    }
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
  std::unique_ptr<nlhe::Engine> engine_;
  std::unique_ptr<ThreadPool> pool_;  // pushfold_exact and loaded solutions
  std::unique_ptr<pushfold::ClassGame> cg_;
  std::unique_ptr<pushfold::Solver> pf_;
  std::unique_ptr<nlhe::PreflopGame> value_game_;
  std::vector<double> profile_;
  uint64_t profile_key_ = 0;
  bool profile_valid_ = false;
  uint32_t values_iteration_ = 0;
  std::map<int32_t, nlhe::NodeValues> value_cache_;
  MetricVec last_metrics_;
  std::vector<double> ev_se_mbb_;  // sampled ev_seat<s>: the standard errors of the last measure() (mbb)
  std::string parent_id_;
  // loaded
  std::unique_ptr<PreflopFile> loaded_file_;
  std::vector<double> loaded_profile_;
  std::string loaded_engine_, loaded_mode_, loaded_provenance_, loaded_summary_root_, loaded_state_, loaded_id_;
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
  e.caps.node_locking = false;
  e.caps.tree_editing = false;
  e.caps.resumable = true;
  e.caps.isomorphism = true;  // 169 preflop classes, lossless
  e.caps.runouts = false;
  e.caps.multiway = true;
  e.caps.preflop = true;
  e.caps.max_seats = 10;
  e.caps.save_modes = save_bit(SaveMode::kFull) | save_bit(SaveMode::kStandard) | save_bit(SaveMode::kPreflopOnly);
  e.caps.card_abstraction = false;  // true once a blueprint has an abstracted postflop (MC10)
  e.caps.sampled = true;
  e.metrics.push_back({"avg_pos_regret_mbb", "Average positive regret", "mbb/hand", true});
  e.metrics.push_back({"samples", "Traversals", "", false});
  e.metrics.push_back({"pruned_pct", "Pruned actions", "%", true});
  e.metrics.push_back({"nashconv_mbb", "NashConv (exact games only)", "mbb/hand", true});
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

std::unique_ptr<session::SolveBackend> open_preflop_solution(const std::string& path, api::Status& out) {
  out = {};
  try {
    auto b = std::make_unique<PreflopBackend>(Kind::kLoaded);
    b->load(path);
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
  return s ? 4 * s->length + (uint64_t(1) << 20) : (uint64_t(1) << 20);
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
  try {
    (void)parse_options(o.engine_json, o.engine_id == kPushfoldExactId, c.flop_roots > 0);
  } catch (const std::exception& e) {
    est.status = {Code::kInvalidArgument, e.what(), "/engine/options"};
    return est;
  }
  est.streets.push_back({api::Street::kPreflop, c.decisions, 0});
  if (o.engine_id == kPushfoldExactId) {
    est.bytes = uint64_t(K) * uint64_t(c.actions) * 8 * 3;
    if (c.flop_roots > 0 || cr.tree.seats() > pushfold::kMaxExactSeats)
      est.warnings.push_back("pushfold_exact solves 2-3 seat trees without flop roots only");
    if (cr.tree.seats() == 3) est.bytes += uint64_t(3) * 169 * 169 * 169 * 8;  // the three-way tensors
  } else {
    uint64_t bytes = 0;
    for (int32_t id : cr.tree.decision_nodes())
      bytes += uint64_t(K) * mccfr::infoset_stride(cr.tree.node(id).num_edges);
    est.bytes = bytes;
    if (c.flop_roots > 0)
      est.warnings.push_back(std::to_string(c.flop_roots) +
                             " flop roots are equity leaves (the pot is shown down on the dealt board) until the "
                             "postflop engine (MC10)");
  }
  est.bytes_available = platform::available_memory_bytes();
  est.fits_ram = est.bytes < uint64_t(0.7 * double(est.bytes_available));
  json d = {{"seats", cr.tree.seats()}, {"decisions", c.decisions}, {"actions", c.actions},
            {"flop_roots", c.flop_roots}, {"allin_terminals", c.allin_terminals}, {"fold_terminals", c.fold_terminals}};
  est.details_json = d.dump();
  return est;
}

}  // namespace gs::mccfr_engine
