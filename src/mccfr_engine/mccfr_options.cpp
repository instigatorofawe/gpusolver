// nlhe_mccfr's engine options and checkpoint state: see mccfr_options.hpp.
#include "mccfr_engine/mccfr_options.hpp"

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <stdexcept>

#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/nlhe_engine.hpp"

namespace gs::mccfr_engine::detail {

namespace nlhe = gs::mccfr::nlhe;

namespace {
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

}  // namespace

Options open_value_options() {
  std::lock_guard lk(g_open_values_mu);
  return g_open_values;
}

bool set_open_values(const std::string& json_text) {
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

bool zero_fingerprint(const std::string& fp) {
  const std::string hex = fp.rfind("sha256:", 0) == 0 ? fp.substr(7) : fp;
  return !hex.empty() && std::all_of(hex.begin(), hex.end(), [](char c) { return c == '0'; });
}
bool abstraction_chosen(const Options& o) { return !o.abs_fingerprint.empty() && !zero_fingerprint(o.abs_fingerprint); }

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


// An abstraction file_hint that does not resolve from the working directory: the file of that name next to the
// solution file, if there is one (else the hint unchanged: the cache and GPUSOLVER_ABS_DIR are tried next).
std::string hint_near(const std::string& hint, const std::string& solution_path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (hint.empty() || solution_path.empty() || fs::exists(hint, ec)) return hint;
  const fs::path p = fs::path(solution_path).parent_path() / fs::path(hint).filename();
  return fs::is_regular_file(p, ec) ? p.string() : hint;
}

}  // namespace gs::mccfr_engine::detail
