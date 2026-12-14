// nlhe_mccfr on Omaha preflop-rooted spots (PL8 second slice): see variant_backend.hpp.
#include "mccfr_engine/variant_backend.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "api/node_flags.hpp"
#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/platform.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/mccfr_options.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/omaha_table_buckets.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "mccfr_engine/variant_engine.hpp"
#include "session/uuid.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr_engine {

namespace {

using namespace detail;  // Options, parse_options, open_value_options, state_to_json / state_from_json, hint_near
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
namespace v = gs::mccfr::variant;
namespace nlhe = gs::mccfr::nlhe;
using stub::McKind;
using stub::McNode;
using stub::McTree;

constexpr const char* kVersion = "0.6.0";

uint32_t save_bit(SaveMode m) { return 1u << uint32_t(m); }

ThreadQos qos_for(api::Performance p) {
  switch (p) {
    case api::Performance::kBackground: return ThreadQos::kUtility;
    case api::Performance::kMax: return ThreadQos::kUserInteractive;
    default: return ThreadQos::kUserInitiated;
  }
}

// "synthetic:merged:K:F,T,R" / "synthetic:iso:K:F,T,R" (kcard_buckets.hpp): the placeholder buckets of a K-card game.
std::shared_ptr<const v::CardBucketing> synthetic_kcard(const std::string& fp, int k) {
  int kk = 0;
  std::array<uint32_t, 3> b{};
  if (!parse_kcard_synthetic(fp, kk, b)) {
    if (fp.rfind("synthetic:merged:", 0) == 0 || fp.rfind("synthetic:iso:", 0) == 0)
      throw std::invalid_argument("engine options: abstraction.fingerprint " + fp + " is malformed");
    return nullptr;
  }
  if (kk != k)
    throw std::invalid_argument("engine options: abstraction.fingerprint " + fp + " is for " + std::to_string(kk) +
                                "-card hands, the spot deals " + std::to_string(k));
  return fp.rfind("synthetic:merged:", 0) == 0 ? v::merged_mod_bucketing(k, b) : v::iso_mod_bucketing(k, b);
}

// Shared immutable full PLO4 hand set (270,725 hands, weight 1.0) for full-range preflop/blueprint queries.
const HandSet& full_plo4_hand_set() {
  static const HandSet hs = [] {
    const HandSpace sp(4);
    std::vector<float> ones(sp.size(), 1.0f);
    return hand_set_from_dense(sp, ones, 0);
  }();
  return hs;
}
constexpr uint64_t kFullPlo4HandsKey = 0x504C4F3446554C4Cull;

uint64_t hash_hand_set(const HandSet& hs) {
  uint64_t h = 1469598103934665603ull ^ uint64_t(hs.k);
  for (const HandIndex id : hs.ids) h = (h ^ id) * 1099511628211ull;
  return h ? h : 1;
}

// The spot of an Omaha job or file.
struct VSpot {
  std::string normalized, key, rules_fp;
  std::unique_ptr<McTree> view;
  std::unique_ptr<rules::PreflopTree> tree;
  Variant variant = Variant::kPlo4;
  BetLimit limit = BetLimit::kPotLimit;
  v::GameSettings settings;  // variant, rake, weights (dense, hand-id order; empty = full)
  bool full_ranges = true;
  int64_t postflop_roots = 0;
  std::vector<std::vector<double>> class_weight;  // per seat, per class: sum of the initial hand weights
  std::vector<HandSet> hand_sets;                 // weighted PLO4 spots: per-seat initial HandSet
  std::vector<uint64_t> hands_keys;               // cache keys parallel to hand_sets
};

VSpot load_vspot(const std::string& text) {
  const spot::CheckResult r = spot::check_preflop_variant(text);
  if (const api::Diagnostic* e = r.first_error()) {
    if (r.legacy) throw BuildError(Code::kFormat, spot::kLegacySpotMessage);
    throw std::invalid_argument((e->pointer.empty() ? std::string("/") : e->pointer) + ": " + e->message);
  }
  VSpot s;
  s.normalized = r.normalized_json;
  s.key = r.spot_key;
  s.rules_fp = rules_fingerprint(s.normalized);
  s.view = std::make_unique<McTree>(stub::parse_mc_spot(s.normalized));
  rules::CompileResult cr = rules::compile_json(s.normalized);
  if (!cr.ok) throw std::invalid_argument("/tree: the preflop tree does not compile");
  s.tree = std::make_unique<rules::PreflopTree>(std::move(cr.tree));
  const std::optional<Variant> var = parse_variant(s.tree->spot().variant);
  if (!var || *var == Variant::kNlhe) throw std::logic_error("the variant backend serves Omaha spots");
  s.variant = *var;
  s.limit = s.tree->spot().limit == rules::Limit::kPotLimit ? BetLimit::kPotLimit : BetLimit::kNoLimit;
  for (int32_t id = 0; id < int32_t(s.tree->size()); ++id)
    if (s.tree->node(id).kind == rules::NodeKind::kFlopRoot && s.tree->node(id).postflop >= 0) ++s.postflop_roots;
  const json n = json::parse(s.normalized);
  s.settings.variant = v::GameVariant::of(s.variant, s.limit);
  s.settings.rake = spot::rake_rule(n["game"]["rake"].dump());
  const v::PreflopClasses& pc = v::preflop_classes(s.variant);
  const int k = hole_cards(s.variant);
  const uint32_t hands = v::hand_count(s.variant);
  const int seats = s.tree->seats();
  for (const json& seat : n["seats"]) s.full_ranges = s.full_ranges && !seat.contains("range");
  s.class_weight.assign(size_t(seats), std::vector<double>(pc.count(), 0.0));
  if (s.full_ranges) {
    for (int q = 0; q < seats; ++q)
      for (uint32_t c = 0; c < pc.count(); ++c) s.class_weight[size_t(q)][c] = double(pc.members(c));
    return s;
  }
  // Weighted ranges (PLO4 / PLO5; the spot layer refuses PLO6 ones): dense weights per seat, hand ids in colex order.
  for (int q = 0; q < seats; ++q) {
    const json& seat = n["seats"][size_t(q)];
    std::vector<float> w(hands, seat.contains("range") ? 0.f : 1.f);
    if (seat.contains("range")) {
      const PloRangeExpr ex = PloRangeExpr::parse(seat["range"].get<std::string>(), k);
      ex.evaluate(w);
    }
    std::vector<double>& cw = s.class_weight[size_t(q)];
    for (uint32_t id = 0; id < hands; ++id)
      if (w[id] > 0) cw[pc.of_id(id)] += double(w[id]);
    if (s.variant == Variant::kPlo4) {
      HandSet hs = hand_set_from_dense(HandSpace::of(Variant::kPlo4), w, 0);
      const uint64_t hk = hash_hand_set(hs);
      s.hand_sets.push_back(std::move(hs));
      s.hands_keys.push_back(hk);
    }
    s.settings.weights.push_back(std::move(w));
  }
  return s;
}

class VariantBackend final : public session::SolveBackend {
 public:
  explicit VariantBackend(bool loaded) : loaded_(loaded) {}

  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override;
  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override {
    std::lock_guard<std::mutex> lk(qh_mu_);
    return memory_ + (hq_cache_ ? hq_cache_->bytes() : 0);
  }
  Capabilities capabilities() const override;
  std::string spot_json() const override { return spot_.normalized; }
  std::string provenance_json() const override;

  void set_performance(api::Performance perf, int32_t threads) override;
  int32_t threads() const override;
  void iterate(uint32_t n) override;
  uint32_t iteration() const override;
  MetricVec measure() override;
  std::string primary_metric() const override { return "avg_pos_regret_mbb"; }

  void value_pass() override {
    values_iteration_ = std::max<uint32_t>(iteration(), 1);
    root_ev_.clear();
  }
  uint32_t values_iteration() const override { return values_iteration_; }

  SaveResult checkpoint(const std::string& file) override;
  std::string checkpoint_file() const override { return engine_ && !bp_ ? opts_.checkpoint_file : std::string(); }
  double checkpoint_every_s() const override { return engine_ && !bp_ ? opts_.checkpoint_every_s : 0.0; }

  PathResolution resolve(const std::string& path) override;
  LineResult line(const std::string& path) override;
  NodeView node(const NodeQuery& q) override;
  NavResult navigate(const NodeQuery& q) override;
  ChanceView chance(const std::string& path) override;
  std::string canonical_path(const std::string& any_form, Status& out) override;
  api::HandTablePage query_hands(const api::HandTableQuery& q) override;

  SaveResult save(const std::string& file, SaveMode mode, const SaveContext& ctx) override;

  void load(const std::string& path);
  ClassRows class_rows(const std::string& path, Status& out);

 private:
  uint32_t classes() const { return v::preflop_class_count(spot_.variant); }
  const std::vector<double>& profile();
  const v::VariantGame& game();
  ThreadPool* pool() { return engine_ ? &engine_->pool() : pool_.get(); }
  json base_provenance() const;
  void setup_blueprint(const LogFn& log);

  // A walk: preflop node ids from the root, or empty with the error.
  std::vector<int32_t> walk(const std::string& path, Status& err) const;
  api::PostflopState flop_state(int32_t pre) const;
  // Per seat and class, the reach to line node `upto` (initial class weight x own strategy along the line).
  // With `line_freq`: also each line action's frequency at its decision (the actor's reach-weighted rows).
  std::vector<std::vector<double>> class_reach(const std::vector<int32_t>& w, size_t upto,
                                               std::vector<double>* line_freq = nullptr);
  const double* row(int32_t id, uint32_t cls);  // the class row at a decision (k entries)
  std::vector<double> action_freq(int32_t id, const std::vector<double>& reach);
  NodeHeader header(const std::vector<int32_t>& w, size_t i, bool line_freq);
  void fill(const std::vector<int32_t>& w, const NodeQuery& q, NodeView& v);
  const std::vector<double>& root_ev();  // chips per hand at the root, counting chips already in the pot (u + paid)
  std::string summary_preflop(const std::vector<double>& prof);

  bool loaded_;
  VSpot spot_;
  Options opts_;
  api::Performance perf_ = api::Performance::kBalanced;
  uint64_t memory_ = 0;
  std::unique_ptr<v::Engine> engine_;
  std::unique_ptr<ThreadPool> pool_;              // opened files
  std::unique_ptr<v::VariantGame> value_game_;     // opened files
  std::shared_ptr<const nlhe::Blueprint> bp_;
  std::shared_ptr<const v::CardBucketing> bk_;
  uint64_t table_bytes_ = 0;  // a gs.abs/1 table's memory (0 for the synthetic placeholders)
  std::string abs_json_;
  std::vector<double> profile_;
  uint64_t profile_key_ = UINT64_MAX;
  uint32_t values_iteration_ = 0;
  std::vector<double> root_ev_, root_se_;
  MetricVec last_metrics_;
  std::vector<double> ev_se_mbb_;
  std::string parent_id_;
  // opened files
  std::unique_ptr<PreflopFile> file_;
  std::string loaded_mode_, loaded_provenance_, loaded_summary_root_, loaded_state_, loaded_id_;
  uint32_t loaded_iteration_ = 0;
  // PL6x: query_hands cache (lazy, thread-safe)
  mutable std::mutex qh_mu_;
  std::unique_ptr<HandQueryCache> hq_cache_;
};

// ---------------------------------------------------------------------------------------------------------
// Build

void VariantBackend::build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) {
  if (loaded_) throw std::logic_error("a loaded solution is not built");
  set_phase("tree");
  spot_ = load_vspot(req.spot_json);
  const rules::PreflopTree& t = *spot_.tree;
  const auto& c = t.counts();
  std::string opts_text = req.options.engine_json;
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
      if (resume->engine != kNlheMccfrId)
        throw BuildError(Code::kUnsupported, "this file was solved by " + resume->engine + ", not " + kNlheMccfrId);
      if (resume->save_mode != "full")
        throw BuildError(Code::kUnsupported, "only Full saves can continue solving (this file is " + resume->save_mode + ")");
      if (resume->rules_fingerprint != spot_.rules_fp)
        throw BuildError(Code::kUnsupported, "the file's rules fingerprint differs from its spot's");
      if (resume->game != preflop_game_name(spot_.variant))
        throw BuildError(Code::kUnsupported, "the file's game " + resume->game + " is not this spot's");
      json base = json::object();
      const json prov = json::parse(resume->provenance_json, nullptr, false);
      if (prov.is_object() && prov.contains("options") && prov["options"].is_object()) base = prov["options"];
      for (auto it = j.begin(); it != j.end(); ++it) base[it.key()] = it.value();
      opts_text = base.dump();
    }
  }
  opts_ = parse_options(opts_text, false, c.flop_roots > 0);
  if (opts_.model != pushfold::TerminalModel::kTrueGame)
    throw std::invalid_argument("engine options: an Omaha spot plays the true game (terminal_model true_game)");
  if (t.spot().leaf.kind == rules::LeafKind::kEqr)
    throw std::invalid_argument("/tree/leaf_model: EQR leaves need class equity tables, which Omaha does not have "
                                "(use the equity leaf model)");
  if (spot_.postflop_roots > 0) {
    if (!abstraction_chosen(opts_)) {
      log(std::to_string(spot_.postflop_roots) +
          " flop roots have a postflop tree, but no card abstraction is chosen (engine option "
          "abstraction.fingerprint): they are equity leaves");
    } else {
      setup_blueprint(log);
    }
  }
  if (resume && bp_)
    throw BuildError(Code::kUnsupported, "a PLO blueprint cannot continue from a file (its saves are Preflop-only)");
  char buf[320];
  std::snprintf(buf, sizeof buf,
                "Building tree... %s %s, %d seats: %lld decision nodes, %lld actions, %lld fold / %lld all-in "
                "terminals, %lld flop roots; %u preflop classes",
                std::string(variant_name(spot_.variant)).c_str(), spot_.limit == BetLimit::kPotLimit ? "pot-limit" : "no-limit",
                t.seats(), (long long)c.decisions, (long long)c.actions, (long long)c.fold_terminals,
                (long long)c.allin_terminals, (long long)c.flop_roots, classes());
  log(buf);
  if (opts_.expected_showdown && t.seats() == 2 && c.flop_roots > 0)
    log("Omaha showdowns are played on the dealt board (no exact Omaha equity table)");
  const int threads = req.options.threads > 0 ? req.options.threads : default_thread_count();
  perf_ = req.options.perf;
  set_phase("allocating");
  v::GameSettings gs = spot_.settings;
  if (bp_) {
    gs.blueprint = bp_;
    gs.buckets = bk_;
    gs.prune_c = opts_.prune_c;
  }
  engine_ = std::make_unique<v::Engine>(rules::PreflopTree(t), std::move(gs), opts_.trainer, threads, qos_for(perf_));
  memory_ = engine_->store_bytes() + table_bytes_ +
            (spot_.full_ranges ? 0 : uint64_t(t.seats()) * v::hand_count(spot_.variant) * 4);
  const auto& o = opts_.trainer;
  std::snprintf(buf, sizeof buf,
                "nlhe_mccfr (%s): %s, seed %llu, T %llu, batch %u, epoch %llu, pass every %llu, store %.2f MB, "
                "SWA multiparty nodes %llu",
                std::string(variant_name(spot_.variant)).c_str(), mccfr::mode_name(o.mode), (unsigned long long)o.seed,
                (unsigned long long)o.iterations_per_round, o.batch, (unsigned long long)o.epoch_iterations,
                (unsigned long long)o.pass_every, double(engine_->store_bytes()) / 1e6,
                (unsigned long long)engine_->swa_multiparty_nodes());
  log(buf);
  if (resume) {
    try {
      verify_tree(*resume, engine_->tree());
      std::vector<float> r;
      std::vector<double> a;
      read_state(*resume, engine_->tree(), r, a);
      const json st = json::parse(resume->state_json);
      const mccfr::TrainerState ts = state_from_json(st);
      engine_->restore(ts, r, a);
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

void VariantBackend::setup_blueprint(const LogFn& log) {
  try {
    bp_ = std::make_shared<const nlhe::Blueprint>(*spot_.tree, spot_.normalized);
  } catch (const std::exception& e) {
    throw std::invalid_argument(std::string("/tree/postflop: ") + e.what());
  }
  const int k = hole_cards(spot_.variant);
  const std::string& fp = opts_.abs_fingerprint;
  if (fp.rfind("synthetic:mod:", 0) == 0)
    throw std::invalid_argument("engine options: abstraction.fingerprint " + fp +
                                " is a hold'em placeholder; an Omaha spot takes synthetic:merged:K:F,T,R, "
                                "synthetic:iso:K:F,T,R or a gs.abs/1 Omaha table");
  bk_ = synthetic_kcard(fp, k);
  if (!bk_) {
    std::shared_ptr<cardabs::OmahaAbstraction> abs;
    try {
      cardabs::ReadOptions ro;
      ro.require_full_size = false;  // refused below with a clearer message
      const std::string want = cardabs::normalize_fingerprint(fp);
      const std::filesystem::path file = v::table_file(want, opts_.abs_file_hint);  // as the estimate finds it
      if (!std::filesystem::exists(file)) throw std::runtime_error("abstraction " + want + " not found: " + file.string());
      abs = std::make_shared<cardabs::OmahaAbstraction>(cardabs::OmahaAbstraction::read_file(file, ro));
      if (abs->fingerprint() != want)
        throw cardabs::FormatError("gs.abs: " + file.string() + " holds " + abs->fingerprint() + ", not " + want);
    } catch (const std::exception& e) {
      throw BuildError(Code::kUnsupported, std::string("abstraction file not found or unreadable: ") + e.what());
    }
    if (abs->hole_cards() != k)
      throw std::invalid_argument("engine options: the abstraction is for " + std::to_string(abs->hole_cards()) +
                                  "-card hands, the spot deals " + std::to_string(k));
    auto tb = v::table_bucketing(std::move(abs));
    if (!tb->covers_all())
      throw BuildError(Code::kUnsupported,
                       "the Omaha abstraction covers only some boards (a reduced build): a blueprint deals every "
                       "board, so it needs a full-size table");
    table_bytes_ = tb->table_bytes();
    bk_ = std::move(tb);
  }
  if (opts_.buckets_given && opts_.buckets != bk_->counts())
    throw std::invalid_argument("engine options: buckets {" + std::to_string(opts_.buckets[0]) + ", " +
                                std::to_string(opts_.buckets[1]) + ", " + std::to_string(opts_.buckets[2]) +
                                "} differ from the abstraction's {" + std::to_string(bk_->buckets(0)) + ", " +
                                std::to_string(bk_->buckets(1)) + ", " + std::to_string(bk_->buckets(2)) + "}");
  json ab = {{"fingerprint", bk_->fingerprint()}};
  ab["id"] = !opts_.abs_id.empty() ? opts_.abs_id : bk_->fingerprint();
  if (!opts_.abs_file_hint.empty()) ab["file_hint"] = std::filesystem::path(opts_.abs_file_hint).filename().string();
  abs_json_ = ab.dump();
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

Capabilities VariantBackend::capabilities() const {
  Capabilities c = nlhe_mccfr_info().caps;
  c.variants = {std::string(variant_name(spot_.variant))};
  c.limits = {spot_.limit == BetLimit::kPotLimit ? "pl" : "nl"};
  c.exact_values = false;
  c.exploitability = false;
  c.node_locking = false;
  c.runouts = false;
  c.isomorphism = false;
  c.card_abstraction = bool(bp_);
  c.hand_tables = spot_.variant == Variant::kPlo4;
  c.resumable = loaded_ ? loaded_mode_ == "full" : !bp_;
  c.save_modes = save_bit(SaveMode::kPreflopOnly);
  if (!bp_) {
    c.save_modes |= save_bit(SaveMode::kStandard);
    if (!loaded_ || loaded_mode_ == "full") c.save_modes |= save_bit(SaveMode::kFull);
  }
  return c;
}

json VariantBackend::base_provenance() const {
  json p = json::object();
  p["engine"] = kNlheMccfrId;
  p["engine_version"] = kVersion;
  p["variant"] = std::string(variant_name(spot_.variant));
  p["preflop_classes"] = classes();
  p["leaf_model"] = "equity";
  p["terminal_model"] = "true_game";
  p["showdown"] = "dealt";
  p["threads"] = const_cast<VariantBackend*>(this)->threads();
  if (engine_) {
    const auto& o = engine_->options();
    p["sampler"] = "es";
    p["mode"] = mccfr::mode_name(o.mode);
    p["seed"] = o.seed;
    p["batch"] = o.batch;
    p["traversals_per_iteration"] = o.iterations_per_round;
    p["mccfr_iterations"] = engine_->iteration();
    p["sampling"] = spot_.full_ranges ? "fisher_yates" : "rejection";
    if (!ev_se_mbb_.empty()) p["ev_estimate"] = {{"deals", opts_.metric_deals}, {"se_mbb", ev_se_mbb_}};
  }
  if (bp_ && bk_) p["abstraction"] = json::parse(abs_json_);
  return p;
}

std::string VariantBackend::provenance_json() const {
  if (loaded_) return loaded_provenance_;
  json p = base_provenance();
  p["iterations"] = iteration();
  p["options"] = opts_.given;
  return p.dump();
}

void VariantBackend::set_performance(api::Performance perf, int32_t threads) {
  perf_ = perf;
  set_current_thread_qos(qos_for(perf));
  const int n = threads > 0 ? threads : default_thread_count();
  if (engine_) engine_->set_threads(n, qos_for(perf));
  if (pool_ && pool_->num_threads() != n) pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{n, 0, qos_for(perf)});
}

int32_t VariantBackend::threads() const {
  if (engine_) return engine_->threads();
  if (pool_) return pool_->num_threads();
  return 0;
}

void VariantBackend::iterate(uint32_t n) {
  if (!engine_) throw std::logic_error("a loaded solution does not iterate");
  engine_->run_rounds(n);
}

uint32_t VariantBackend::iteration() const { return engine_ ? uint32_t(engine_->rounds()) : loaded_iteration_; }

const std::vector<double>& VariantBackend::profile() {
  if (loaded_) return profile_;
  const uint64_t key = engine_->iteration();
  if (key != profile_key_) {
    profile_ = engine_->average_profile();
    profile_key_ = key;
  }
  return profile_;
}

const v::VariantGame& VariantBackend::game() {
  if (engine_) return engine_->game();
  return *value_game_;
}

MetricVec VariantBackend::measure() {
  MetricVec m;
  const uint32_t it = iteration();
  const double to_mbb = 1000.0 / double(spot_.tree->spot().bb);
  const int n = spot_.tree->seats();
  if (!engine_) return last_metrics_;
  const auto apr = engine_->avg_pos_regret();
  double mean = 0;
  for (double x : apr) mean += x / double(apr.size());
  m.push_back({"avg_pos_regret_mbb", mean * to_mbb, it});
  m.push_back({"samples", double(engine_->iteration()) * double(n), it});
  const mccfr::TrainerStats st = engine_->stats();
  m.push_back({"pruned_pct", st.prunable_actions ? 100.0 * double(st.pruned_actions) / double(st.prunable_actions) : 0.0,
               it});
  const auto rv = v::root_values(engine_->game(), profile(), bp_ ? &engine_->postflop_policy() : nullptr,
                                 opts_.metric_deals, opts_.trainer.seed + 7919, &engine_->pool());
  ev_se_mbb_.assign(size_t(n), 0.0);
  for (int s = 0; s < n; ++s) {
    m.push_back({"ev_seat" + std::to_string(s), rv.mean[size_t(s)] * to_mbb, it});
    ev_se_mbb_[size_t(s)] = rv.se[size_t(s)] * to_mbb;
  }
  last_metrics_ = m;
  return m;
}

// ---------------------------------------------------------------------------------------------------------
// Queries

std::vector<int32_t> VariantBackend::walk(const std::string& path, Status& err) const {
  err = {};
  // The preflop part ends at the first deal step.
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
    const size_t colon = steps[i].find(':');
    const std::string act = colon == std::string::npos ? steps[i] : steps[i].substr(colon + 1);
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
  std::vector<int32_t> w = spot_.view->walk(d == steps.size() ? path : prefix, err);
  if (w.empty() || d == steps.size()) return w;
  const McNode& fr = spot_.view->node(w.back());
  if (fr.kind != McKind::kFlop) {
    err = {Code::kNotFound, "not a chance node", steps[d]};
    return {};
  }
  if (bp_ && bp_->root_of_pre(w.back()) >= 0)
    err = {Code::kUnsupported, "browsing the postflop of a PLO blueprint is not available yet", steps[d]};
  else
    err = {Code::kNotFound, "postflop is not part of this solution", steps[d]};
  return {};
}

api::PostflopState VariantBackend::flop_state(int32_t pre) const {
  const McNode& nd = spot_.view->node(pre);
  if (nd.kind != McKind::kFlop) return api::PostflopState::kNone;
  const bool has_post = bp_ && bp_->root_of_pre(pre) >= 0;
  if (nd.live() > 2 && !has_post) return api::PostflopState::kMultiway;
  return api::PostflopState::kNoPostflop;  // a PLO blueprint's postflop is not browsable yet
}

const double* VariantBackend::row(int32_t id, uint32_t cls) {
  const rules::Node& rn = spot_.tree->node(id);
  return profile().data() + size_t(classes()) * size_t(spot_.tree->action_offset(rn.decision)) +
         size_t(cls) * rn.num_edges;
}

std::vector<std::vector<double>> VariantBackend::class_reach(const std::vector<int32_t>& w, size_t upto,
                                                             std::vector<double>* line_freq) {
  std::vector<std::vector<double>> r = spot_.class_weight;
  const uint32_t C = classes();
  for (size_t i = 0; i < upto && i + 1 < w.size(); ++i) {
    const McNode& nd = spot_.view->node(w[i]);
    if (nd.kind != McKind::kDecision) continue;
    const size_t a = size_t(spot_.view->node(w[i + 1]).index_in_parent);
    std::vector<double>& rs = r[size_t(nd.actor)];
    if (line_freq) line_freq->push_back(action_freq(w[i], rs)[a]);
    for (uint32_t c = 0; c < C; ++c)
      if (rs[c] > 0) rs[c] *= row(w[i], c)[a];
  }
  return r;
}

std::vector<double> VariantBackend::action_freq(int32_t id, const std::vector<double>& reach) {
  const size_t k = spot_.tree->node(id).num_edges;
  std::vector<double> f(k, 0.0);
  double tot = 0;
  for (uint32_t c = 0; c < classes(); ++c) {
    if (!(reach[c] > 0)) continue;
    const double* p = row(id, c);
    for (size_t a = 0; a < k; ++a) f[a] += reach[c] * p[a];
    tot += reach[c];
  }
  for (double& x : f) x = tot > 0 ? x / tot : 0;
  return f;
}

NodeHeader VariantBackend::header(const std::vector<int32_t>& w, size_t i, bool line_freq) {
  NodeHeader h;
  const McNode& nd = spot_.view->node(w[i]);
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
  if (nd.kind != McKind::kDecision && !line_freq) return h;
  // One pass along the line (one reach copy, not one per earlier decision): the reach to node i and, on the way,
  // the frequency of each action the line takes.
  std::vector<double> taken_freq;
  const auto reach = class_reach(w, i, line_freq ? &taken_freq : nullptr);
  if (nd.kind == McKind::kDecision) {
    h.actions = nd.actions;
    h.action_freq = action_freq(w[i], reach[size_t(nd.actor)]);
    if (i + 1 < w.size()) h.taken = spot_.view->node(w[i + 1]).index_in_parent;
  }
  if (line_freq) {
    double f = 1;
    for (double x : taken_freq) f *= x;
    h.line_freq = f;
  }
  return h;
}

const std::vector<double>& VariantBackend::root_ev() {
  if (!root_ev_.empty()) return root_ev_;
  const v::VariantGame& g = game();
  const int n = g.num_players();
  const auto rv = v::root_values(g, profile(), engine_ && bp_ ? &engine_->postflop_policy() : nullptr,
                                 std::max<int64_t>(opts_.metric_deals, 1), opts_.trainer.seed + 7919, pool());
  root_ev_.assign(size_t(n), 0.0);
  root_se_.assign(size_t(n), 0.0);
  for (int s = 0; s < n; ++s) {
    root_ev_[size_t(s)] = rv.mean[size_t(s)] + g.paid_at(0, s);  // chips won from the pot as it stands
    root_se_[size_t(s)] = rv.se[size_t(s)];
  }
  return root_ev_;
}

void VariantBackend::fill(const std::vector<int32_t>& w, const NodeQuery& q, NodeView& v) {
  const size_t last = w.size() - 1;
  const stub::McSpot& sp = spot_.view->spot();
  const int n = sp.n;
  v.header = header(w, last, (q.fields & api::kLineFreq) != 0);
  for (int s = 0; s < n; ++s) v.seats.push_back({s, sp.ids[size_t(s)], sp.positions[size_t(s)]});
  v.resolved_path = spot_.view->node(w[last]).path;
  v.iteration = iteration();
  v.values_iteration = values_iteration_;
  v.values_stale = values_iteration_ < v.iteration;
  v.values_estimated = true;
  const McNode& nd = spot_.view->node(w[last]);
  if (nd.kind == McKind::kFlop) {
    for (int s = 0; s < n; ++s)
      if (!nd.folded[size_t(s)]) v.live_seats.push_back(s);
    const api::PostflopState st = flop_state(w[last]);
    api::detail::set_postflop(v.flags, st);
    if (bp_ && bp_->root_of_pre(w[last]) >= 0)
      v.flags.postflop_reason = "browsing the postflop of a PLO blueprint is not available yet";
  }
  // Range level only (plo.md §6.2): per seat the class reach, summed; the actor's frequencies and combos.
  const auto reach = class_reach(w, last);
  for (int s = 0; s < n; ++s) {
    double tot = 0;
    for (double x : reach[size_t(s)]) tot += x;
    v.seat_combos.push_back(tot);
  }
  if (nd.kind == McKind::kDecision && (q.fields & api::kStrategy)) {
    const std::vector<double>& ra = reach[size_t(nd.actor)];
    const size_t k = nd.actions.size();
    v.action_combos.assign(k, 0.0);
    for (uint32_t c = 0; c < classes(); ++c) {
      if (!(ra[c] > 0)) continue;
      const double* p = row(w[last], c);
      for (size_t a = 0; a < k; ++a) v.action_combos[a] += ra[c] * p[a];
    }
    v.action_freq = v.header.action_freq;
  }
  if ((q.fields & api::kValues) && last == 0) {
    const std::vector<double>& ev = root_ev();
    v.seat_ev.assign(ev.begin(), ev.end());
  }
}

PathResolution VariantBackend::resolve(const std::string& path) {
  PathResolution r;
  const std::vector<int32_t> w = walk(path, r.status);
  if (w.empty()) return r;
  r.display_path = r.resolved_path = spot_.view->node(w.back()).path;
  return r;
}

LineResult VariantBackend::line(const std::string& path) {
  LineResult r;
  const std::vector<int32_t> w = walk(path, r.status);
  if (w.empty()) return r;
  for (size_t i = 0; i < w.size(); ++i) r.nodes.push_back(header(w, i, false));
  return r;
}

NodeView VariantBackend::node(const NodeQuery& q) {
  NodeView v;
  const std::vector<int32_t> w = walk(q.path, v.status);
  if (w.empty()) return v;
  fill(w, q, v);
  return v;
}

NavResult VariantBackend::navigate(const NodeQuery& q) {
  NavResult r;
  const std::vector<int32_t> w = walk(q.path, r.status);
  if (w.empty()) return r;
  if (q.with_line)
    for (size_t i = 0; i < w.size(); ++i) r.line.push_back(header(w, i, (q.fields & api::kLineFreq) != 0));
  fill(w, q, r.node);
  return r;
}

ChanceView VariantBackend::chance(const std::string& path) {
  ChanceView v;
  const std::vector<int32_t> w = walk(path, v.status);
  if (w.empty()) return v;
  v.path = spot_.view->node(w.back()).path;
  if (spot_.view->node(w.back()).kind != McKind::kFlop) {
    v.status = {Code::kInvalidArgument, "not a chance node", v.path};
    return v;
  }
  api::detail::flop_chance(v, flop_state(w.back()));
  if (bp_ && bp_->root_of_pre(w.back()) >= 0) {
    v.postflop_reason = "browsing the postflop of a PLO blueprint is not available yet";
    v.status = {Code::kUnsupported, v.postflop_reason, v.path};
  }
  return v;
}

std::string VariantBackend::canonical_path(const std::string& any_form, Status& out) {
  std::string p = any_form;
  const std::string scheme = "isolver://open?";
  if (p.rfind(scheme, 0) == 0) {
    const size_t k = p.find("path=");
    p = k == std::string::npos ? "-" : p.substr(k + 5, p.find('&', k) - (k + 5));
  }
  if (p.rfind("r:", 0) == 0) {
    out = {Code::kUnsupported, "\"r:\" node ids do not exist for preflop-rooted spots", p};
    return {};
  }
  const std::vector<int32_t> w = walk(p, out);
  return w.empty() ? std::string() : spot_.view->node(w.back()).path;
}

ClassRows VariantBackend::class_rows(const std::string& path, Status& out) {
  ClassRows r;
  const std::vector<int32_t> w = walk(path, out);
  if (w.empty()) return r;
  const McNode& nd = spot_.view->node(w.back());
  if (nd.kind != McKind::kDecision) {
    out = {Code::kInvalidArgument, "not a decision node", nd.path};
    return r;
  }
  r.actor = nd.actor;
  r.classes = classes();
  r.actions = int(nd.actions.size());
  r.rows.resize(size_t(r.classes) * size_t(r.actions));
  for (uint32_t c = 0; c < r.classes; ++c) std::copy_n(row(w.back(), c), r.actions, r.rows.begin() + std::ptrdiff_t(c) * r.actions);
  r.weight = class_reach(w, w.size() - 1)[size_t(nd.actor)];
  return r;
}

api::HandTablePage VariantBackend::query_hands(const api::HandTableQuery& q) {
  api::HandTablePage page;
  auto qfail = [&](Code code, std::string msg, std::string loc) {
    page.status = {code, std::move(msg), std::move(loc)};
    return page;
  };
  if (!spot_.view || !spot_.tree) return qfail(Code::kStale, "no solution", "");
  if (spot_.variant != Variant::kPlo4)
    return qfail(Code::kUnsupported, "hand tables for preflop/blueprint solutions currently support PLO4 only", "");

  const int nseats = spot_.tree->seats();
  if (q.seat < -1 || q.seat >= nseats)
    return qfail(Code::kInvalidArgument,
                 "seat must be -1 (the actor) or 0 to " + std::to_string(nseats - 1), "seat");

  // Split path into steps; find first deal step ("D...") to separate preflop and blueprint postflop.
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
  size_t deal_idx = steps.size();
  for (size_t i = 0; i < steps.size(); ++i) {
    const size_t colon = steps[i].find(':');
    const std::string act = colon == std::string::npos ? steps[i] : steps[i].substr(colon + 1);
    if (!act.empty() && act[0] == 'D') {
      deal_idx = i;
      break;
    }
  }
  std::string pre_path = "-";
  if (deal_idx > 0) {
    pre_path.clear();
    for (size_t i = 0; i < deal_idx; ++i) pre_path += (i ? "/" : "") + steps[i];
  }
  Status err;
  const std::vector<int32_t> w_pre = spot_.view->walk(deal_idx == steps.size() ? q.path : pre_path, err);
  if (w_pre.empty()) {
    page.status = err;
    return page;
  }

  auto seat_hands = [&](int seat) -> std::pair<const HandSet&, uint64_t> {
    if (spot_.full_ranges) return {full_plo4_hand_set(), kFullPlo4HandsKey};
    return {spot_.hand_sets[size_t(seat)], spot_.hands_keys[size_t(seat)]};
  };
  auto get_cache = [&]() -> HandQueryCache& {
    std::lock_guard<std::mutex> lk(qh_mu_);
    if (!hq_cache_) hq_cache_ = std::make_unique<HandQueryCache>();
    return *hq_cache_;
  };
  const v::PreflopClasses& pc = v::preflop_classes(spot_.variant);

  // ---- Preflop node ----
  if (deal_idx == steps.size()) {
    const McNode& nd = spot_.view->node(w_pre.back());
    int seat = q.seat;
    if (seat < 0) {
      if (nd.kind != McKind::kDecision)
        return qfail(Code::kInvalidArgument, "no seat acts at this node: name a seat", "seat");
      seat = nd.actor;
    }
    const auto [hs, hk] = seat_hands(seat);
    const size_t n = size_t(hs.size());
    const auto cr = class_reach(w_pre, w_pre.size() - 1);
    const std::vector<double>& c_reach = cr[size_t(seat)];
    const std::vector<double>& c_init = spot_.class_weight[size_t(seat)];
    std::vector<float> reach(n, 0.0f);
    for (size_t i = 0; i < n; ++i) {
      const uint32_t cls = pc.of_id(hs.ids[i]);
      const double ratio = c_init[cls] > 0.0 ? c_reach[cls] / c_init[cls] : 0.0;
      reach[i] = float(double(hs.weights[i]) * ratio);
    }
    api::StringVec actions;
    std::vector<float> strategy;
    if (nd.kind == McKind::kDecision && seat == nd.actor) {
      const size_t na = nd.actions.size();
      actions.reserve(na);
      for (const api::Action& a : nd.actions) actions.push_back(a.token);
      strategy.assign(na * n, 0.0f);
      const int32_t pre_id = w_pre.back();
      for (size_t i = 0; i < n; ++i) {
        const double* p = row(pre_id, pc.of_id(hs.ids[i]));
        for (size_t a = 0; a < na; ++a) strategy[a * n + i] = float(p[a]);
      }
    }
    HandQueryView v;
    v.variant = spot_.variant;
    v.hands = &hs;
    v.hands_key = hk;
    v.reach = reach;
    v.actions = std::move(actions);
    v.strategy = strategy;
    v.pot = double(nd.pot());
    return gs::query_hands(v, q, get_cache());
  }

  // ---- Blueprint postflop node ----
  const McNode& fr = spot_.view->node(w_pre.back());
  if (fr.kind != McKind::kFlop) return qfail(Code::kNotFound, "not a chance node", steps[deal_idx]);
  const int r = bp_ ? bp_->root_of_pre(w_pre.back()) : -1;
  if (r < 0) return qfail(Code::kNotFound, "postflop is not part of this solution", steps[deal_idx]);
  if (!bk_ || !engine_)
    return qfail(Code::kUnsupported, "postflop strategy is not available for this solution", steps[deal_idx]);

  if (steps[deal_idx].find(':') != std::string::npos)
    return qfail(Code::kInvalidArgument, "a deal has no seat", steps[deal_idx]);
  const auto flop = parse_cards(std::string_view(steps[deal_idx]).substr(1));
  if (!flop || flop->empty()) return qfail(Code::kInvalidArgument, "malformed step", steps[deal_idx]);
  if (flop->size() != 3) return qfail(Code::kNotFound, "a flop root deals three cards", steps[deal_idx]);
  std::vector<Card> board = *flop;
  std::sort(board.begin(), board.end(), std::greater<Card>());
  if (board[0] == board[1] || board[1] == board[2])
    return qfail(Code::kInvalidArgument, "a card is dealt twice", steps[deal_idx]);

  const spot::MultiwayTree& at = bp_->mw_tree_of(r);
  const nlhe::PostflopRoot& root = bp_->root(r);
  std::vector<uint32_t> w_post{0};
  for (size_t i = deal_idx + 1; i < steps.size(); ++i) {
    std::string st = steps[i];
    if (st.empty()) return qfail(Code::kInvalidArgument, "empty path step", st);
    const uint32_t cur = w_post.back();
    const spot::MwNode& tn = at.node(cur);
    const auto kids = at.children(cur);
    std::string spfx;
    if (const size_t colon = st.find(':'); colon != std::string::npos) {
      spfx = st.substr(0, colon);
      st = st.substr(colon + 1);
    }
    if (tn.kind == gs::NodeKind::kChance) {
      const auto dc = st.size() > 1 && st[0] == 'D' ? parse_cards(std::string_view(st).substr(1)) : std::nullopt;
      if (!spfx.empty() || !dc || dc->size() != 1) {
        return qfail(dc && dc->size() > 1 ? Code::kNotFound : Code::kInvalidArgument,
                     dc && dc->size() > 1 ? "the turn and the river deal one card" : "malformed step", steps[i]);
      }
      if (std::find(board.begin(), board.end(), (*dc)[0]) != board.end())
        return qfail(Code::kNotFound, "the card is already on the board", steps[i]);
      board.push_back((*dc)[0]);
      w_post.push_back(kids[0]);
      continue;
    }
    if (!st.empty() && st[0] == 'D') return qfail(Code::kNotFound, "not a chance node", steps[i]);
    if (tn.kind != gs::NodeKind::kDecision) return qfail(Code::kNotFound, "no action after a terminal", steps[i]);
    const int actor_seat = root.seat[tn.player];
    if (!spfx.empty() && spfx != spot_.view->spot().ids[size_t(actor_seat)])
      return qfail(Code::kInvalidArgument, "seat prefix does not match the actor", steps[i]);
    int32_t next = -1;
    for (size_t a = 0; a < kids.size(); ++a)
      if (to_string(at.node(kids[a]).action) == st) next = int32_t(kids[a]);
    if (next < 0) {
      const bool well_formed = st == "F" || st == "X" || st == "C" ||
                               ((st[0] == 'R' || st[0] == 'A' || st[0] == 'B') && st.size() > 1 &&
                                std::all_of(st.begin() + 1, st.end(), [](char ch) { return ch >= '0' && ch <= '9'; }));
      return qfail(well_formed ? Code::kNotFound : Code::kInvalidArgument,
                   well_formed ? "no such action" : "malformed step", steps[i]);
    }
    w_post.push_back(uint32_t(next));
  }

  const spot::MwNode& last_tn = at.node(w_post.back());
  const int actor = last_tn.kind == gs::NodeKind::kDecision ? int(root.seat[last_tn.player]) : -1;
  int seat = q.seat;
  if (seat < 0) {
    if (actor < 0) return qfail(Code::kInvalidArgument, "no seat acts at this node: name a seat", "seat");
    seat = actor;
  }

  const auto [hs, hk] = seat_hands(seat);
  const size_t n = size_t(hs.size());
  CardMask final_bm = 0;
  for (const Card c : board) final_bm |= card_bit(c);

  // Folded preflop seats (not in this postflop pot) have zero reach and no postflop buckets/strategy.
  const bool seat_in_pot = root.player_of(seat) >= 0;
  std::vector<float> reach(n, 0.0f);
  std::vector<int32_t> buckets(n, -1);
  api::StringVec actions;
  std::vector<float> strategy;

  if (seat_in_pot) {
    const auto cr = class_reach(w_pre, w_pre.size() - 1);
    const std::vector<double>& c_reach = cr[size_t(seat)];
    const std::vector<double>& c_init = spot_.class_weight[size_t(seat)];
    for (size_t i = 0; i < n; ++i) {
      if (hs.masks[i] & final_bm) continue;
      const uint32_t cls = pc.of_id(hs.ids[i]);
      const double ratio = c_init[cls] > 0.0 ? c_reach[cls] / c_init[cls] : 0.0;
      reach[i] = float(double(hs.weights[i]) * ratio);
    }

    const nlhe::PostflopPolicy& pol = engine_->postflop_policy();
    std::vector<double> row_buf;
    for (size_t j = 0; j + 1 < w_post.size(); ++j) {
      const spot::MwNode& tn = at.node(w_post[j]);
      if (tn.kind != gs::NodeKind::kDecision || int(root.seat[tn.player]) != seat) continue;
      const auto kids = at.children(w_post[j]);
      const size_t taken_a = size_t(std::find(kids.begin(), kids.end(), w_post[j + 1]) - kids.begin());
      const int slot = street_index(tn.street);
      const size_t na = kids.size();
      const uint32_t pub = bp_->public_id(r, w_post[j]);
      row_buf.resize(na);
      std::unordered_map<uint32_t, float> bucket_prob;
      v::CardBucketing::BoardState bstate{};
      bk_->prepare(slot, board.data(), bstate);
      for (size_t i = 0; i < n; ++i) {
        if (!(reach[i] > 0.0f)) continue;
        const uint32_t b = bk_->bucket(slot, hs.cards[i], bstate);
        auto [it, inserted] = bucket_prob.emplace(b, 0.0f);
        if (inserted) {
          pol.row(pub, b, row_buf.data());
          it->second = float(row_buf[taken_a]);
        }
        reach[i] *= it->second;
      }
    }

    const int last_slot = street_index(last_tn.street);
    {
      v::CardBucketing::BoardState bstate{};
      bk_->prepare(last_slot, board.data(), bstate);
      for (size_t i = 0; i < n; ++i) {
        if (hs.masks[i] & final_bm) continue;
        buckets[i] = int32_t(bk_->bucket(last_slot, hs.cards[i], bstate));
      }
    }

    if (last_tn.kind == gs::NodeKind::kDecision && seat == actor) {
      const auto kids = at.children(w_post.back());
      const size_t na = kids.size();
      actions.reserve(na);
      for (const uint32_t kid : kids) actions.push_back(to_string(at.node(kid).action));
      const uint32_t pub = bp_->public_id(r, w_post.back());
      row_buf.resize(na);
      std::unordered_map<int32_t, size_t> b_idx;
      std::vector<float> b_probs;
      strategy.assign(na * n, 0.0f);
      for (size_t i = 0; i < n; ++i) {
        if (buckets[i] < 0) continue;
        auto [it, inserted] = b_idx.emplace(buckets[i], b_probs.size());
        if (inserted) {
          pol.row(pub, uint32_t(buckets[i]), row_buf.data());
          for (size_t a = 0; a < na; ++a) b_probs.push_back(float(row_buf[a]));
        }
        const size_t base = it->second;
        for (size_t a = 0; a < na; ++a) strategy[a * n + i] = b_probs[base + a];
      }
    }
  }

  HandQueryView v;
  v.variant = spot_.variant;
  v.board = board;
  v.hands = &hs;
  v.hands_key = hk;
  v.reach = reach;
  v.actions = std::move(actions);
  v.strategy = strategy;
  v.pot = double(bp_->pot_chips(r, w_post.back()));
  v.buckets = buckets;
  return gs::query_hands(v, q, get_cache());
}

// ---------------------------------------------------------------------------------------------------------
// Saves and opened files

std::string VariantBackend::summary_preflop(const std::vector<double>& prof) {
  const McTree& t = *spot_.view;
  const uint32_t C = classes();
  // Depth-first with one reach vector per seat, updated in place: a child changes only the actor's vector, so each
  // level keeps a copy of that one vector to restore (depth x classes doubles, not seats x classes per open node:
  // 7.7 MB per seat at PLO6; pl8.md §10.10). The same products in the same order as a copy per child.
  std::vector<std::vector<double>> reach = spot_.class_weight;
  std::vector<std::pair<int32_t, json>> out;
  auto visit = [&](auto&& self, int32_t id) -> void {
    const McNode& nd = t.node(id);
    if (nd.kind != McKind::kDecision) return;
    const rules::Node& rn = spot_.tree->node(id);
    const size_t k = nd.actions.size();
    const double* base = prof.data() + size_t(C) * size_t(spot_.tree->action_offset(rn.decision));
    std::vector<double>& ra = reach[size_t(nd.actor)];
    std::vector<double> f(k, 0.0);
    double tot = 0;
    for (uint32_t c = 0; c < C; ++c) {
      if (!(ra[c] > 0)) continue;
      for (size_t a = 0; a < k; ++a) f[a] += ra[c] * base[size_t(c) * k + a];
      tot += ra[c];
    }
    json acts = json::array(), freq = json::array();
    for (size_t a = 0; a < k; ++a) {
      acts.push_back(nd.actions[a].token);
      freq.push_back(tot > 0 ? f[a] / tot : 0.0);
    }
    out.emplace_back(id, json{{"path", nd.path},
                              {"actor", t.spot().ids[size_t(nd.actor)]},
                              {"actions", acts},
                              {"action_freq", freq},
                              {"seat_combos", tot}});
    bool has_decision_child = false;
    for (size_t a = 0; a < k; ++a) has_decision_child = has_decision_child || t.node(nd.children[a]).kind == McKind::kDecision;
    if (!has_decision_child) return;
    const std::vector<double> saved = ra;
    for (size_t a = 0; a < k; ++a) {
      if (t.node(nd.children[a]).kind != McKind::kDecision) continue;
      std::vector<double>& rc = reach[size_t(nd.actor)];
      for (uint32_t c = 0; c < C; ++c)
        if (saved[c] > 0) rc[c] = saved[c] * base[size_t(c) * k + a];
      self(self, nd.children[a]);
      rc = saved;
    }
  };
  visit(visit, 0);
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  json nodes = json::array();
  for (auto& x : out) nodes.push_back(std::move(x.second));
  return json{{"schema", "gs.summary.preflop/1"},
              {"unit", "range frequency; hands of " + std::to_string(v::hand_count(spot_.variant))},
              {"nodes", nodes}}
      .dump();
}

SaveResult VariantBackend::checkpoint(const std::string& file) {
  SaveContext ctx;
  ctx.solution_id = session::make_uuid_v7();
  ctx.progress.iteration = iteration();
  ctx.progress.metrics = last_metrics_;
  return save(file, SaveMode::kFull, ctx);
}

SaveResult VariantBackend::save(const std::string& file, SaveMode mode, const SaveContext& ctx) {
  SaveResult r;
  std::string m;
  switch (mode) {
    case SaveMode::kFull: m = "full"; break;
    case SaveMode::kStandard: m = "standard"; break;
    case SaveMode::kPreflopOnly: m = "preflop_only"; break;
    default: break;
  }
  if (m.empty() || (m == "full" && loaded_ && loaded_mode_ != "full")) {
    r.status = {Code::kUnsupported, "save mode not supported by nlhe_mccfr for this solution", ""};
    return r;
  }
  if (bp_ && m != "preflop_only") {
    r.status = {Code::kUnsupported,
                "a PLO blueprint saves Preflop-only for now (its postflop rows have no reader yet)", ""};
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
    in.classes = classes();
    in.game = preflop_game_name(spot_.variant);
    in.hand_space_json = hand_space_json(spot_.variant);
    const std::vector<double>& prof = profile();
    in.profile = prof;
    json prov;
    if (loaded_) {
      prov = json::parse(loaded_provenance_);
      if (!loaded_id_.empty()) prov["parent_solution_id"] = loaded_id_;
      in.summary_root_json = loaded_summary_root_;
    } else {
      prov = json::parse(solfile::make_provenance(ctx.progress, "cpu", opts_.given.dump(), iteration()));
      const json base = base_provenance();
      for (auto it = base.begin(); it != base.end(); ++it) prov[it.key()] = it.value();
      if (!parent_id_.empty()) prov["parent_solution_id"] = parent_id_;
      json root = json::object(), evs = json::array(), metrics = json::object();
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
      if (!ev_se_mbb_.empty()) root["ev_se"] = ev_se_mbb_;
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
      if (loaded_) {
        in.state_json = loaded_state_;
        raw_r = raw_section(*file_, "state/regrets");
        raw_a = raw_section(*file_, "state/averages");
        in.raw_regrets = &raw_r;
        in.raw_averages = &raw_a;
      } else {
        // A state record (classes x k f64) must stay within the reader's chunk bound.
        const rules::PreflopTree& t = *spot_.tree;
        for (int32_t id : t.decision_nodes())
          if (uint64_t(classes()) * t.node(id).num_edges * 8 > solfile::kMaxChunkRaw) {
            r.status = {Code::kUnsupported, "a Full save of this tree passes the gs.sol chunk bound (64 MiB per record)",
                        ""};
            return r;
          }
        engine_->export_tables(regrets, averages);
        in.regrets = regrets;
        in.averages = averages;
        in.state_json = state_to_json(engine_->state(), opts_.prune_c).dump();
      }
    }
    r = save_preflop(file, in);
    if (r.status.ok() && loaded_) {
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

void VariantBackend::load(const std::string& path) {
  file_ = std::make_unique<PreflopFile>(read_preflop_header(path));
  const PreflopFile& f = *file_;
  if (!variant_of_preflop_game(f.game))
    throw solfile::FormatError("gs.sol: game " + f.game + " is not an Omaha preflop solution");
  try {
    spot_ = load_vspot(f.spot_json);
  } catch (const std::exception& e) {
    throw solfile::FormatError(std::string("gs.sol: the stored spot does not compile: ") + e.what());
  }
  if (spot_.normalized != f.spot_json) throw solfile::FormatError("gs.sol: the stored spot is not normalized");
  if (preflop_game_name(spot_.variant) != f.game)
    throw solfile::FormatError("gs.sol: game " + f.game + " does not match the stored spot's variant");
  verify_tree(f, *spot_.tree);
  profile_ = read_profile(f, *spot_.tree);
  loaded_mode_ = f.save_mode;
  loaded_provenance_ = f.provenance_json;
  loaded_summary_root_ = f.summary_root_json;
  loaded_state_ = f.state_json;
  loaded_id_ = f.info.header["solution_id"].as_string("solution_id");
  const json root = json::parse(f.summary_root_json, nullptr, false);
  loaded_iteration_ = root.is_object() && root.contains("iteration") ? root["iteration"].get<uint32_t>() : 0;
  const Options d = open_value_options();
  opts_.metric_deals = d.metric_deals;
  // Values of an opened file: the game without postflop (a Preflop-only save of a blueprint plays its flop roots as
  // equity leaves, as the hold'em engine's opened Preflop-only files do).
  pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{default_thread_count(), 0, qos_for(perf_)});
  value_game_ = std::make_unique<v::VariantGame>(*spot_.tree, spot_.settings);
  memory_ = uint64_t(profile_.size()) * 8;
  values_iteration_ = std::max<uint32_t>(loaded_iteration_, 1);
}

}  // namespace

bool parse_kcard_synthetic(const std::string& fp, int& k, std::array<uint32_t, 3>& buckets) {
  for (const char* kind : {"synthetic:merged:", "synthetic:iso:"}) {
    const std::string pre = kind;
    if (fp.rfind(pre, 0) != 0) continue;
    int kk = 0;
    unsigned f = 0, t = 0, r = 0;
    char tail = 0;
    if (std::sscanf(fp.c_str() + pre.size(), "%d:%u,%u,%u%c", &kk, &f, &t, &r, &tail) != 4 || f == 0 || t == 0 ||
        r == 0 || kk < 2 || kk > 6)
      return false;
    k = kk;
    buckets = {f, t, r};
    return true;
  }
  return false;
}

bool is_omaha_preflop_spot(const std::string& spot_json) {
  try {
    json doc = json::parse(spot_json);
    if (doc.is_object() && doc.value("schema", "") == "gs.spotdoc/2" && doc.contains("spot")) doc = doc["spot"];
    if (!doc.is_object() || doc.value("schema", "") != "gs.spot/2") return false;
    if (!doc.contains("start") || !doc["start"].is_object() || doc["start"].value("street", "") != "preflop")
      return false;
    if (!doc.contains("game") || !doc["game"].is_object() || !doc["game"].contains("variant") ||
        !doc["game"]["variant"].is_string())
      return false;
    const std::optional<Variant> var = parse_variant(doc["game"]["variant"].get<std::string>());
    return var && *var != Variant::kNlhe;
  } catch (const std::exception&) {
    return false;
  }
}

std::unique_ptr<session::SolveBackend> make_variant_backend() { return std::make_unique<VariantBackend>(false); }

std::unique_ptr<session::SolveBackend> open_variant_solution(const std::string& path, api::Status& out) {
  out = {};
  try {
    auto b = std::make_unique<VariantBackend>(true);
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

ClassRows variant_class_rows(session::SolveBackend& b, const std::string& path, api::Status& out) {
  auto* vb = dynamic_cast<VariantBackend*>(&b);
  if (!vb) {
    out = {Code::kUnsupported, "not an Omaha preflop solution", path};
    return {};
  }
  return vb->class_rows(path, out);
}

}  // namespace gs::mccfr_engine
