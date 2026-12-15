// Standalone three-way postflop spots behind gs::api (MC14): see flop_backend.hpp.
#include "mccfr_engine/flop_backend.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <stdexcept>
#include <thread>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_categories.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/flop_game.hpp"
#include "mccfr_engine/mccfr_options.hpp"
#include "mccfr_engine/node_equity.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "session/uuid.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr_engine {

namespace {

using api::ActionKind;
using api::Code;
using api::NodeQuery;
using api::NodeView;
using api::SaveMode;
using api::SaveResult;
using api::Status;
using detail::Options;
using nlohmann::json;
using session::BuildError;
namespace nlhe = gs::mccfr::nlhe;
namespace sjson = gs::solfile::json;
using solfile::FormatError;

constexpr int P = nlhe::FlopGame::kPlayers;
constexpr const char* kStreetSection[3] = {"strategy/flop/buckets", "strategy/turn/buckets", "strategy/river/buckets"};
constexpr uint64_t kDefaultMetricDeals = 4096;  // the sampled best response: deals unless metric_deals is given

ThreadQos qos_for(api::Performance p) {
  switch (p) {
    case api::Performance::kBackground: return ThreadQos::kUtility;
    case api::Performance::kMax: return ThreadQos::kUserInteractive;
    default: return ThreadQos::kUserInitiated;
  }
}
uint32_t save_bit(SaveMode m) { return 1u << uint32_t(m); }

void put_u8(std::string& b, uint32_t v) { b.push_back(char(uint8_t(v))); }
void put_u16(std::string& b, uint32_t v) {
  const uint16_t x = uint16_t(v);
  b.append(reinterpret_cast<const char*>(&x), 2);
}
void put_u32(std::string& b, uint32_t v) { b.append(reinterpret_cast<const char*>(&v), 4); }
void put_f32(std::string& b, float v) { b.append(reinterpret_cast<const char*>(&v), 4); }

// tree/mw (flop_backend.hpp).
std::string tree_mw_bytes(const spot::MultiwayTree& t) {
  std::string b;
  b.reserve(t.size() * 28);
  for (uint32_t i = 0; i < t.size(); ++i) {
    const spot::MwNode& n = t.node(i);
    put_u32(b, n.parent < 0 ? 0xFFFFFFFFu : uint32_t(n.parent));
    put_u8(b, uint32_t(n.kind));
    put_u8(b, uint32_t(street_index(n.street) + 1));
    put_u8(b, n.player);
    put_u8(b, uint32_t(n.action.kind));
    put_u8(b, n.num_children);
    put_u8(b, n.runout ? 1u : 0u);
    put_u16(b, n.folded);
    put_u32(b, uint32_t(n.action.amount));
    for (int p = 0; p < P; ++p) put_u32(b, uint32_t(n.commit[size_t(p)]));
  }
  return b;
}

std::vector<uint32_t> street_decisions(const mccfr::PublicTree& pt, const nlhe::FlopGame& g, int slot) {
  std::vector<uint32_t> v;
  for (uint32_t i = 0; i < pt.size(); ++i)
    if (pt.nodes[i].kind == mccfr::NodeKind::kDecision && g.street_slot(i) == slot) v.push_back(i);
  return v;
}
std::vector<uint32_t> all_decisions(const mccfr::PublicTree& pt) {
  std::vector<uint32_t> v;
  for (uint32_t i = 0; i < pt.size(); ++i)
    if (pt.nodes[i].kind == mccfr::NodeKind::kDecision) v.push_back(i);
  return v;
}

// The spot: checked, normalized, compiled.
struct Spot {
  std::string normalized, key;
  spot::MultiwaySpot ms;
};
Spot load_spot(const std::string& text) {
  spot::CheckResult r = spot::check_multiway(text);
  if (const api::Diagnostic* e = r.first_error()) {
    if (r.legacy) throw BuildError(Code::kFormat, spot::kLegacySpotMessage);
    throw std::invalid_argument((e->pointer.empty() ? std::string("/") : e->pointer) + ": " + e->message);
  }
  if (!r.mw) throw std::invalid_argument("/seats: not a three-seat postflop spot");
  return {r.normalized_json, r.spot_key, std::move(*r.mw)};
}

// A file's header (nlhe_postflop3).
struct Flop3File {
  solfile::FileInfo info;
  std::string save_mode, spot_json, spot_key, provenance_json, summary_root_json, state_json, engine;
  std::string abstraction_json, abstraction_fingerprint, abstraction_file_hint;
  std::array<uint32_t, 3> buckets{};
};
Flop3File read_header(const std::string& path) {
  Flop3File f;
  f.info = solfile::read_container(path, [](const std::string& n) {
    return n == "tree/mw" || n == "summary/root" || n == kStreetSection[0] || n == kStreetSection[1] ||
           n == kStreetSection[2];
  });
  const sjson::Value& h = f.info.header;
  try {
    if (h["game"].as_string("game") != kGameNlhePostflop3)
      throw FormatError("gs.sol: not an nlhe_postflop3 solution (game " + h["game"].as_string("game") + ")");
    if (h["seats"].as_int("seats") != P) throw FormatError("gs.sol: an nlhe_postflop3 solution has three seats");
    f.save_mode = h["save_mode"].as_string("save_mode");
    if (f.save_mode != "full" && f.save_mode != "standard") throw FormatError("gs.sol: unknown save_mode " + f.save_mode);
    f.spot_json = sjson::canonical(h["spot"]);
    if (const sjson::Value* k = h.find("spot_key"); k && k->is_string()) f.spot_key = k->as_string();
    f.provenance_json = sjson::canonical(h["provenance"]);
    if (const sjson::Value* e = h["provenance"].find("engine"); e && e->is_string()) f.engine = e->as_string();
    if (const sjson::Value* st = h.find("state")) f.state_json = sjson::canonical(*st);
    const sjson::Value& ab = h["abstraction"];
    f.abstraction_json = sjson::canonical(ab);
    f.abstraction_fingerprint = ab["fingerprint"].as_string("abstraction.fingerprint");
    if (const sjson::Value* fh = ab.find("file_hint"); fh && fh->is_string()) f.abstraction_file_hint = fh->as_string();
    const char* names[3] = {"flop", "turn", "river"};
    for (int slot = 0; slot < 3; ++slot) {
      const int64_t B = h["layout"]["buckets"][names[slot]].as_int("layout.buckets");
      if (B < 1 || B > 65535) throw FormatError("gs.sol: layout.buckets out of range");
      f.buckets[size_t(slot)] = uint32_t(B);
    }
    if (h["layout"]["quant"].as_string("layout.quant") != "f32") throw FormatError("gs.sol: layout.quant must be f32");
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: bad header: ") + e.what());
  }
  for (const char* r : {"tree/mw", "summary/root", kStreetSection[0], kStreetSection[1], kStreetSection[2]})
    if (!f.info.find(r)) throw FormatError(std::string("gs.sol: missing required section ") + r);
  f.summary_root_json = solfile::read_section(f.info, *f.info.find("summary/root"));
  return f;
}

std::string raw_section(const Flop3File& f, const std::string& name) {
  const solfile::SectionRef* s = f.info.find(name);
  return s ? solfile::read_section(f.info, *s) : std::string();
}

// ---------------------------------------------------------------------------------------------------------

class Flop3Backend final : public session::SolveBackend {
 public:
  explicit Flop3Backend(bool loaded) : loaded_(loaded) {}

  // ---- Build
  void build(const session::BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    if (loaded_) throw std::logic_error("a loaded solution is not built");
    set_phase("tree");
    spot_ = load_spot(req.spot_json);
    std::string opts_text = req.options.engine_json;
    std::unique_ptr<Flop3File> resume;
    {
      json j = opts_text.empty() ? json::object() : json::parse(opts_text, nullptr, false);
      if (j.is_object() && j.contains("_resume_file")) {
        const std::string file = j["_resume_file"].get<std::string>();
        try {
          resume = std::make_unique<Flop3File>(read_header(file));
        } catch (const FormatError& e) {
          throw BuildError(Code::kFormat, e.what());
        } catch (const std::exception& e) {
          throw BuildError(Code::kIo, e.what());
        }
        if (resume->engine != kNlheMccfrId)
          throw BuildError(Code::kUnsupported, "this file was solved by " + resume->engine + ", not nlhe_mccfr");
        if (resume->save_mode != "full")
          throw BuildError(Code::kUnsupported,
                           "only Full saves can continue solving (this file is " + resume->save_mode + ")");
        json base = json::object();
        const json prov = json::parse(resume->provenance_json, nullptr, false);
        if (prov.is_object() && prov.contains("options") && prov["options"].is_object()) base = prov["options"];
        for (auto it = j.begin(); it != j.end(); ++it) base[it.key()] = it.value();
        opts_text = base.dump();
      }
    }
    opts_ = detail::parse_options(opts_text, false, true);
    if (opts_.model != pushfold::TerminalModel::kTrueGame)
      throw std::invalid_argument("engine options: three-way postflop spots play the true game (terminal_model true_game)");
    if (!detail::abstraction_chosen(opts_))
      throw std::invalid_argument(
          "engine options: three-way postflop spots solve over card buckets: choose an abstraction "
          "(abstraction.fingerprint: a gs.abs/1 file's sha256 or \"synthetic:mod:F,T,R\")");
    load_abstraction(opts_.abs_fingerprint, detail::hint_near(opts_.abs_file_hint, resume ? resume->info.path : ""));
    if (opts_.buckets_given && opts_.buckets != bk_->counts())
      throw std::invalid_argument("engine options: buckets differ from the abstraction's");
    if (resume && resume->abstraction_fingerprint != bk_->fingerprint())
      throw BuildError(Code::kUnsupported, "continuing needs the same abstraction: the file has " +
                                               resume->abstraction_fingerprint + ", these options give " +
                                               bk_->fingerprint());
    json ab = {{"fingerprint", bk_->fingerprint()}};
    ab["id"] = !opts_.abs_id.empty() ? opts_.abs_id : bk_->is_synthetic() ? bk_->fingerprint() : bk_->file_name();
    ab["file_hint"] = !opts_.abs_file_hint.empty() ? std::filesystem::path(opts_.abs_file_hint).filename().string()
                                                   : bk_->file_name();
    abs_json_ = ab.dump();
    make_game();
    const spot::MultiwayTree& mt = game_->template_tree();
    const auto dec = mt.decisions();
    char buf[400];
    std::snprintf(buf, sizeof buf,
                  "Building tree... three-way %s spot: %zu nodes, decisions flop %lld, turn %lld, river %lld; buckets "
                  "%u / %u / %u (%s)",
                  street_name(spot_.ms.street), mt.size(), (long long)dec[0], (long long)dec[1], (long long)dec[2],
                  bk_->buckets(0), bk_->buckets(1), bk_->buckets(2), bk_->fingerprint().c_str());
    log(buf);
    set_phase("allocating");
    const int threads = req.options.threads > 0 ? req.options.threads : default_thread_count();
    perf_ = req.options.perf;
    pool_ = std::make_unique<ThreadPool>(ThreadPoolOptions{threads, 0, qos_for(perf_)});
    trainer_ = std::make_unique<mccfr::Trainer<nlhe::FlopGame>>(*game_, opts_.trainer, *pool_);
    memory_ = trainer_->store().bytes() + bk_->table_bytes();
    const auto& o = opts_.trainer;
    std::snprintf(buf, sizeof buf, "nlhe_mccfr (three-way postflop): %s, seed %llu, T %llu, batch %u, epoch %llu, store %.2f MB",
                  mccfr::mode_name(o.mode), (unsigned long long)o.seed, (unsigned long long)o.iterations_per_round,
                  o.batch, (unsigned long long)o.epoch_iterations, double(trainer_->store().bytes()) / 1e6);
    log(buf);
    if (o.pruning.enabled) log("pruning: not used on three-way postflop spots (no thresholds; every action is traversed)");
    if (resume) {
      try {
        verify_tree(*resume);
        std::vector<float> r;
        std::vector<double> a;
        read_state(*resume, r, a);
        trainer_->restore(detail::state_from_json(json::parse(resume->state_json)), r, a);
      } catch (const FormatError& e) {
        throw BuildError(Code::kFormat, e.what());
      } catch (const std::invalid_argument& e) {
        throw BuildError(Code::kUnsupported, e.what());
      }
      parent_id_ = json::parse(resume->info.header_text).value("solution_id", "");
      std::snprintf(buf, sizeof buf, "Continuing %s at MCCFR iteration %llu (round %llu)", resume->info.path.c_str(),
                    (unsigned long long)trainer_->iteration(), (unsigned long long)trainer_->rounds());
      log(buf);
    }
  }

  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return memory_; }
  api::Capabilities capabilities() const override {
    api::Capabilities c = nlhe_mccfr_info().caps;
    // PL8 second slice: a solution names its own variant and limit (the engine lists Omaha too).
    c.variants = {"nlhe"};
    c.limits = {spot_.ms.tree.limit == BetLimit::kPotLimit ? "pl" : "nl"};
    c.card_abstraction = true;
    c.runouts = false;  // runout reports weigh two seats against each other
    c.node_locking = false;
    c.preflop = false;
    c.max_seats = P;
    c.resumable = !loaded_ || loaded_mode_ == "full";
    c.save_modes = save_bit(SaveMode::kStandard) | (c.resumable ? save_bit(SaveMode::kFull) : 0u);
    return c;
  }
  std::string spot_json() const override { return spot_.normalized; }
  std::string provenance_json() const override {
    if (loaded_) return loaded_provenance_;
    json p = base_provenance();
    p["iterations"] = iteration();
    return p.dump();
  }

  // ---- Solve
  void set_performance(api::Performance perf, int32_t threads) override {
    perf_ = perf;
    set_current_thread_qos(qos_for(perf));
    if (!pool_) return;
    const int n = threads > 0 ? threads : default_thread_count();
    if (n != pool_->num_threads()) {
      auto fresh = std::make_unique<ThreadPool>(ThreadPoolOptions{n, 0, qos_for(perf)});
      trainer_->set_pool(*fresh);
      pool_ = std::move(fresh);
    } else {
      pool_->set_qos(qos_for(perf));
    }
  }
  int32_t threads() const override { return pool_ ? pool_->num_threads() : 0; }
  void iterate(uint32_t n) override {
    if (!trainer_) throw std::logic_error("a loaded solution does not iterate");
    trainer_->run_rounds(n);
  }
  uint32_t iteration() const override { return trainer_ ? uint32_t(trainer_->rounds()) : loaded_iteration_; }

  // Average positive regret, then each seat's value and best-response gain on a fixed sample of deals
  // (SampledFlopGame + evaluate_exact: an upward-biased estimate of the abstraction's best response, mc14.md §7).
  // exploitability_chips = the mean gain over the three seats; % of the starting pot.
  api::MetricVec measure() override {
    api::MetricVec m;
    const uint32_t it = iteration();
    const double bb = std::max(1.0, spot_.ms.bb / spot_.ms.chip_unit);  // engine chips per big blind
    if (trainer_) {
      const auto apr = trainer_->avg_pos_regret();
      double mean = 0;
      for (double x : apr) mean += x / double(apr.size());
      m.push_back({"avg_pos_regret_mbb", mean * 1000.0 / bb, it});
      m.push_back({"samples", double(trainer_->iteration()) * P, it});
    }
    const uint64_t n = opts_.given.contains("metric_deals") ? uint64_t(opts_.metric_deals) : kDefaultMetricDeals;
    const nlhe::SampledFlopGame sg(*game_, n, opts_.trainer.seed + 7919);
    const mccfr::ExactResult e = mccfr::evaluate_exact(sg, [&](uint32_t node, uint32_t cls, double* out) {
      row(node, cls, out);
    });
    const double pot = std::max(1.0, double(game_->template_tree().config().starting_pot));
    double gain_sum = 0;
    values_.assign(P, 0.0);
    for (int s = 0; s < P; ++s) {
      const double g = std::max(0.0, e.best_response[size_t(s)] - e.value[size_t(s)]);
      gain_sum += g;
      values_[size_t(s)] = e.value[size_t(s)];
      m.push_back({"gain_pct_seat" + std::to_string(s), 100.0 * g / pot, it});
    }
    const double chips = gain_sum / P * spot_.ms.chip_unit;
    m.push_back({"exploitability_chips", chips, it});
    m.push_back({"exploitability_pct", 100.0 * gain_sum / P / pot, it});
    for (int s = 0; s < P; ++s) m.push_back({"ev_seat" + std::to_string(s), values_[size_t(s)] * 1000.0 / bb, it});
    metric_deals_used_ = n;
    last_metrics_ = m;
    return m;
  }
  std::string primary_metric() const override { return "exploitability_pct"; }

  // ---- Values
  void value_pass() override {
    values_iteration_ = std::max<uint32_t>(1, iteration());
    value_cache_.clear();
  }
  uint32_t values_iteration() const override { return values_iteration_; }

  // ---- Checkpoints
  SaveResult checkpoint(const std::string& file) override {
    session::SaveContext ctx;
    ctx.solution_id = session::make_uuid_v7();
    ctx.progress.iteration = iteration();
    ctx.progress.metrics = last_metrics_;
    return save(file, SaveMode::kFull, ctx);
  }
  std::string checkpoint_file() const override { return trainer_ ? opts_.checkpoint_file : std::string(); }
  double checkpoint_every_s() const override { return trainer_ ? opts_.checkpoint_every_s : 0.0; }

  // ---- Queries
  session::PathResolution resolve(const std::string& path) override {
    session::PathResolution r;
    const Walk w = walk(path, r.status);
    if (w.empty()) return r;
    r.display_path = r.resolved_path = w.paths.back();
    return r;
  }
  api::LineResult line(const std::string& path) override {
    api::LineResult r;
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
  api::NavResult navigate(const NodeQuery& q) override {
    api::NavResult r;
    const Walk w = walk(q.path, r.status);
    if (w.empty()) return r;
    LineEval ev(w);
    if (q.with_line)
      for (size_t i = 0; i < w.size(); ++i) r.line.push_back(header(ev, i, (q.fields & api::kLineFreq) != 0));
    fill(ev, q, r.node);
    return r;
  }
  api::ChanceView chance(const std::string& path) override {
    api::ChanceView v;
    const Walk w = walk(path, v.status);
    if (w.empty()) return v;
    const size_t last = w.size() - 1;
    v.path = w.paths[last];
    const spot::MwNode& tn = mt().node(w.nodes[last]);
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
  std::string canonical_path(const std::string& any_form, Status& out) override {
    std::string p = any_form;
    const std::string scheme = "isolver://open?";
    if (p.rfind(scheme, 0) == 0) {
      const size_t k = p.find("path=");
      p = k == std::string::npos ? "-" : p.substr(k + 5, p.find('&', k) - (k + 5));
    }
    if (p.rfind("r:", 0) == 0) {
      out = {Code::kUnsupported, "Pio node ids do not exist for three-way spots", p};
      return {};
    }
    const Walk w = walk(p, out);
    return w.empty() ? std::string() : w.paths.back();
  }
  api::HandRow hand_row(const std::string& path, int32_t combo, bool want_values) override {
    if (want_values) return SolveBackend::hand_row(path, combo, true);
    api::HandRow out;
    out.path = path;
    out.combo = combo;
    if (combo < 0 || combo >= api::kNumCombos) {
      out.status = {Code::kInvalidArgument, "combo out of range (expected 0..1325)", path};
      return out;
    }
    const Walk w = walk(path, out.status);
    if (w.empty()) return out;
    const size_t last = w.size() - 1;
    out.path = w.paths[last];
    const uint32_t node = w.nodes[last];
    const spot::MwNode& tn = mt().node(node);
    if (tn.kind != gs::NodeKind::kDecision) {
      out.status = {Code::kInvalidArgument, "not a decision node", out.path};
      return out;
    }
    const int actor = int(tn.player);
    const int A = int(tn.num_children);
    out.actor = actor;
    out.values_estimated = true;
    out.actions.reserve(size_t(A));
    for (int a = 0; a < A; ++a) out.actions.push_back(action_of(node, a));

    const Hole hole = combo_hole(combo);
    const CardMask bm = board_mask(w, last);
    const bool blocked = (combo_mask(combo) & bm) != 0;

    std::array<int32_t, 3> slot_bucket{-1, -1, -1};
    auto bucket_of = [&](int slot) -> int32_t {
      if (slot_bucket[size_t(slot)] < 0) {
        slot_bucket[size_t(slot)] = int32_t(bk_->bucket(slot, hole, w.board.data()));
      }
      return slot_bucket[size_t(slot)];
    };
    if (!blocked) {
      out.bucket = bucket_of(game_->street_slot(node));
    }

    double stack_buf[mccfr::kMaxActions];
    std::vector<double> heap_buf;
    auto row_ptr = [&](size_t k) -> double* {
      if (k <= size_t(mccfr::kMaxActions)) return stack_buf;
      heap_buf.resize(k);
      return heap_buf.data();
    };

    float r = blocked ? 0.f : spot_.ms.ranges[size_t(actor)].weights()[size_t(combo)];
    if (r > 0.f) {
      for (size_t i = 0; i < last; ++i) {
        if (actor_of(w, i) != actor) continue;
        const uint32_t ni = w.nodes[i];
        const size_t k = mt().node(ni).num_children;
        const int32_t b = bucket_of(game_->street_slot(ni));
        double* rw = row_ptr(k);
        row(ni, uint32_t(b), rw);
        r *= float(rw[taken(w, i)]);
        if (!(r > 0.f)) {
          r = 0.f;
          break;
        }
      }
    }

    out.reach = r;
    out.present = r > 0.f;
    out.probs.assign(size_t(A), 0.f);
    if (out.present) {
      double* rw = row_ptr(size_t(A));
      row(node, uint32_t(out.bucket), rw);
      for (int a = 0; a < A; ++a) out.probs[size_t(a)] = float(rw[a]);
    }
    return out;
  }

  // ---- Save
  SaveResult save(const std::string& file, SaveMode mode, const session::SaveContext& ctx) override {
    SaveResult r;
    const std::string m = mode == SaveMode::kFull ? "full" : mode == SaveMode::kStandard ? "standard" : "";
    if (m.empty() || (m == "full" && loaded_ && loaded_mode_ != "full")) {
      r.status = {Code::kUnsupported, "save mode not supported by nlhe_mccfr for this three-way spot", ""};
      return r;
    }
    try {
      std::vector<solfile::ContainerSection> secs;
      secs.push_back({"tree/mw", "raw", "", tree_mw_bytes(mt()), true});
      const std::string tree_fp = solfile::fingerprint(secs.back().bytes);
      const mccfr::PublicTree& pt = game_->tree();
      for (int slot = 0; slot < 3; ++slot) {
        if (loaded_) {
          secs.push_back({kStreetSection[slot], "chunked", "", raw_section(*loaded_file_, kStreetSection[slot]), true});
          continue;
        }
        const std::vector<uint32_t> nodes = street_decisions(pt, *game_, slot);
        const uint32_t B = bk_->buckets(slot);
        secs.push_back({kStreetSection[slot], "chunked", "",
                        solfile::chunked_section(kChunkKindF32Strategy, nodes.size(),
                                                 [&](uint64_t i, std::string& out) {
                                                   const uint32_t node = nodes[i];
                                                   const uint32_t k = pt.nodes[node].num_children;
                                                   double rw[mccfr::kMaxActions];
                                                   out.reserve(size_t(B) * (k - 1) * 4);
                                                   for (uint32_t b = 0; b < B; ++b) {
                                                     row(node, b, rw);
                                                     for (uint32_t a = 0; a + 1 < k; ++a) put_f32(out, float(rw[a]));
                                                   }
                                                 }),
                        true});
      }
      json prov;
      std::string summary;
      if (loaded_) {
        prov = json::parse(loaded_provenance_);
        if (!loaded_id_.empty()) prov["parent_solution_id"] = loaded_id_;
        summary = loaded_summary_;
      } else {
        prov = json::parse(solfile::make_provenance(ctx.progress, "cpu", opts_.given.dump(), iteration()));
        const json base = base_provenance();
        for (auto it = base.begin(); it != base.end(); ++it) prov[it.key()] = it.value();
        if (!parent_id_.empty()) prov["parent_solution_id"] = parent_id_;
        json metrics = json::object();
        for (const api::Metric& x : ctx.progress.metrics.empty() ? last_metrics_ : ctx.progress.metrics)
          if (std::isfinite(x.value)) metrics[x.id] = x.value;
        json root = {{"ev", values_.empty() ? std::vector<double>(P, 0.0) : values_},
                     {"iteration", iteration()},
                     {"metrics", metrics}};
        summary = root.dump();
      }
      secs.push_back({"summary/root", "json", "", sjson::canonical(sjson::parse(summary)), true});
      std::string state_json;
      if (m == "full") {
        if (loaded_) {
          state_json = loaded_state_;
          secs.push_back({"state/regrets", "chunked", "", raw_section(*loaded_file_, "state/regrets"), false});
          secs.push_back({"state/averages", "chunked", "", raw_section(*loaded_file_, "state/averages"), false});
        } else {
          state_json = detail::state_to_json(trainer_->state(), opts_.prune_c).dump();
          const std::vector<uint32_t> all = all_decisions(pt);
          const mccfr::Store& st = trainer_->store();
          secs.push_back({"state/regrets", "chunked", "",
                          solfile::chunked_section(
                              solfile::kChunkKindState, all.size(),
                              [&](uint64_t i, std::string& out) {
                                const mccfr::PublicNode& n = pt.nodes[all[i]];
                                for (uint32_t c = 0; c < n.num_classes; ++c)
                                  out.append(reinterpret_cast<const char*>(st.regrets(all[i], c)), 4 * size_t(n.num_children));
                              },
                              solfile::kZstdLevelState, true),
                          false});
          secs.push_back({"state/averages", "chunked", "",
                          solfile::chunked_section(
                              kChunkKindF64State, all.size(),
                              [&](uint64_t i, std::string& out) {
                                const mccfr::PublicNode& n = pt.nodes[all[i]];
                                for (uint32_t c = 0; c < n.num_classes; ++c)
                                  out.append(reinterpret_cast<const char*>(st.averages(all[i], c)), 8 * size_t(n.num_children));
                              },
                              solfile::kZstdLevelState, true),
                          false});
        }
      }
      json h = json::object();
      h["schema"] = solfile::kSchema;
      h["game"] = kGameNlhePostflop3;
      h["seats"] = P;
      h["solution_id"] = ctx.solution_id;
      h["save_mode"] = m;
      h["spot"] = json::parse(spot_.normalized);
      if (!spot_.key.empty()) h["spot_key"] = spot_.key;
      h["provenance"] = prov;
      h["abstraction"] = json::parse(abs_json_);
      h["layout"] = {{"buckets", {{"flop", bk_->buckets(0)}, {"turn", bk_->buckets(1)}, {"river", bk_->buckets(2)}}},
                     {"quant", "f32"}};
      h["tree"] = {{"fingerprint", tree_fp}, {"nodes", mt().size()}, {"section", "tree/mw"}};
      if (m == "full") h["state"] = json::parse(state_json);
      r = solfile::save_container(file, ctx.solution_id, sjson::parse(h.dump()), secs);
      if (r.status.ok() && loaded_) {
        loaded_provenance_ = prov.dump();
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

  // ---- Loaded files
  void load(const std::string& path, const std::string& abstraction_file) {
    loaded_file_ = std::make_unique<Flop3File>(read_header(path));
    const Flop3File& f = *loaded_file_;
    try {
      spot_ = load_spot(f.spot_json);
    } catch (const std::exception& e) {
      throw FormatError(std::string("gs.sol: the stored spot does not check: ") + e.what());
    }
    try {
      load_abstraction(f.abstraction_fingerprint,
                       !abstraction_file.empty() ? abstraction_file : detail::hint_near(f.abstraction_file_hint, path));
    } catch (const std::exception& e) {
      throw BuildError(Code::kUnsupported, std::string("abstraction missing: ") + e.what());
    }
    if (bk_->counts() != f.buckets) throw FormatError("gs.sol: layout.buckets differ from the abstraction's");
    abs_json_ = f.abstraction_json;
    make_game();
    verify_tree(f);
    // strategy/<street>/buckets
    const mccfr::PublicTree& pt = game_->tree();
    loaded_offset_.assign(pt.size(), 0);
    for (int slot = 0; slot < 3; ++slot) {
      const std::vector<uint32_t> nodes = street_decisions(pt, *game_, slot);
      const uint32_t B = bk_->buckets(slot);
      uint64_t total = 0;
      for (uint32_t node : nodes) {
        loaded_offset_[node] = total;
        total += uint64_t(B) * (pt.nodes[node].num_children - 1);
      }
      std::vector<float>& v = loaded_values_[size_t(slot)];
      v.assign(size_t(total), 0.f);
      solfile::read_chunked(
          f.info, *f.info.find(kStreetSection[slot]), kChunkKindF32Strategy, nodes.size(),
          [&](uint64_t i) { return size_t(B) * (pt.nodes[nodes[i]].num_children - 1) * 4; },
          [&](uint64_t i, const char* bytes) {
            const size_t len = size_t(B) * (pt.nodes[nodes[i]].num_children - 1);
            float* dst = v.data() + loaded_offset_[nodes[i]];
            std::memcpy(dst, bytes, len * 4);
            for (size_t j = 0; j < len; ++j)
              if (!(dst[j] >= 0.f && dst[j] <= 1.0001f))
                throw FormatError(std::string("gs.sol: ") + kStreetSection[slot] + " probability out of range");
          });
    }
    loaded_mode_ = f.save_mode;
    loaded_provenance_ = f.provenance_json;
    loaded_summary_ = f.summary_root_json;
    loaded_state_ = f.state_json;
    loaded_id_ = json::parse(f.info.header_text).value("solution_id", "");
    const json root = json::parse(f.summary_root_json, nullptr, false);
    if (root.is_object()) {
      loaded_iteration_ = root.value("iteration", 0u);
      if (root.contains("ev") && root["ev"].is_array() && root["ev"].size() == size_t(P))
        values_ = root["ev"].get<std::vector<double>>();
    }
    const json prov = json::parse(f.provenance_json, nullptr, false);
    if (prov.is_object() && prov.contains("options") && prov["options"].is_object()) {
      try {
        opts_ = detail::parse_options(prov["options"].dump(), false, true);
      } catch (const std::exception&) {
        opts_ = Options{};
      }
    }
    // MC19: an opened file values with the default value options, or the tests' budget (set_open_value_options),
    // as an opened blueprint does.
    {
      const Options d = detail::open_value_options();
      opts_.value_deals = d.value_deals;
      opts_.value_se_bb = d.value_se_bb;
      opts_.value_seconds = d.value_seconds;
    }
    memory_ = bk_->table_bytes() + 4 * (loaded_values_[0].size() + loaded_values_[1].size() + loaded_values_[2].size());
    values_iteration_ = std::max<uint32_t>(1, loaded_iteration_);
  }

 private:
  // ---- Game and strategy
  void load_abstraction(const std::string& fp, const std::string& hint) {
    try {
      bk_ = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(fp, hint));
    } catch (const std::exception& e) {
      throw BuildError(Code::kUnsupported, e.what());
    }
  }
  void make_game() {
    try {
      game_ = std::make_unique<nlhe::FlopGame>(spot_.ms, bk_);
    } catch (const std::invalid_argument& e) {
      throw std::invalid_argument(std::string("/seats: ") + e.what());
    }
    init_street_base();
  }
  const spot::MultiwayTree& mt() const { return game_->template_tree(); }
  // The average strategy of (node, bucket): the trainer's, or the file's (rows completed with the remainder).
  void row(uint32_t node, uint32_t bucket, double* out) const {
    if (trainer_) {
      trainer_->average_strategy(node, bucket, out);
      return;
    }
    const uint32_t k = game_->tree().nodes[node].num_children;
    const float* v = loaded_values_[size_t(game_->street_slot(node))].data() + loaded_offset_[node] +
                     size_t(bucket) * (k - 1);
    double sum = 0;
    for (uint32_t a = 0; a + 1 < k; ++a) {
      out[a] = double(v[a]);
      sum += out[a];
    }
    out[k - 1] = std::max(0.0, 1.0 - sum);
    const double t = sum + out[k - 1];
    if (t > 0)
      for (uint32_t a = 0; a < k; ++a) out[a] /= t;
  }
  void verify_tree(const Flop3File& f) const {
    const std::string mine = tree_mw_bytes(mt());
    if (raw_section(f, "tree/mw") != mine)
      throw FormatError("gs.sol: the file's tree/mw differs from the tree its spot builds");
  }
  void read_state(const Flop3File& f, std::vector<float>& regrets, std::vector<double>& averages) const {
    const mccfr::PublicTree& pt = game_->tree();
    const std::vector<uint32_t> all = all_decisions(pt);
    std::vector<uint64_t> off(all.size() + 1, 0);
    for (size_t i = 0; i < all.size(); ++i)
      off[i + 1] = off[i] + uint64_t(pt.nodes[all[i]].num_classes) * pt.nodes[all[i]].num_children;
    regrets.assign(size_t(off.back()), 0.f);
    averages.assign(size_t(off.back()), 0.0);
    const solfile::SectionRef* r = f.info.find("state/regrets");
    const solfile::SectionRef* a = f.info.find("state/averages");
    if (!r || !a) throw FormatError("gs.sol: no state sections (not a Full save)");
    solfile::read_chunked(
        f.info, *r, solfile::kChunkKindState, all.size(), [&](uint64_t i) { return size_t(off[i + 1] - off[i]) * 4; },
        [&](uint64_t i, const char* bytes) { std::memcpy(regrets.data() + off[i], bytes, size_t(off[i + 1] - off[i]) * 4); },
        true);
    solfile::read_chunked(
        f.info, *a, kChunkKindF64State, all.size(), [&](uint64_t i) { return size_t(off[i + 1] - off[i]) * 8; },
        [&](uint64_t i, const char* bytes) { std::memcpy(averages.data() + off[i], bytes, size_t(off[i + 1] - off[i]) * 8); },
        true);
  }
  json base_provenance() const {
    json p = json::object();
    p["engine"] = kNlheMccfrId;
    p["engine_version"] = "0.6.0";
    p["game"] = kGameNlhePostflop3;
    p["threads"] = threads();
    p["abstraction"] = json::parse(abs_json_);
    if (trainer_) {
      const auto& o = trainer_->options();
      p["sampler"] = "es";
      p["mode"] = mccfr::mode_name(o.mode);
      p["seed"] = o.seed;
      p["batch"] = o.batch;
      p["traversals_per_iteration"] = o.iterations_per_round;
      p["mccfr_iterations"] = trainer_->iteration();
      if (metric_deals_used_ > 0) p["best_response_estimate"] = {{"deals", metric_deals_used_}, {"kind", "sampled"}};
    }
    return p;
  }
  static const char* street_name(Street s) { return s == Street::kFlop ? "flop" : s == Street::kTurn ? "turn" : "river"; }

  // ---- Walks
  struct Walk {
    std::vector<uint32_t> nodes;     // template node ids from the root (empty: the walk failed)
    std::vector<uint8_t> nboard;     // per node: board cards dealt there
    std::vector<std::string> paths;  // per node: canonical path
    std::vector<Card> board;         // the spot's board, then the cards dealt on the path
    bool empty() const { return nodes.empty(); }
    size_t size() const { return nodes.size(); }
  };
  static Walk fail(Walk& w) {
    w.nodes.clear();
    return std::move(w);
  }
  Walk walk(const std::string& path, Status& err) const {
    Walk w;
    err = {};
    w.board = spot_.ms.board;
    w.nodes.push_back(0);
    w.nboard.push_back(uint8_t(w.board.size()));
    w.paths.push_back("-");
    if (path.empty() || path == "-") return w;
    std::vector<std::string> steps;
    for (size_t pos = 0;;) {
      const size_t end = path.find('/', pos);
      steps.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
      if (end == std::string::npos) break;
      pos = end + 1;
    }
    const spot::MultiwayTree& t = mt();
    for (const std::string& step : steps) {
      std::string st = step;
      if (st.empty()) {
        err = {Code::kInvalidArgument, "empty path step", step};
        return fail(w);
      }
      const uint32_t cur = w.nodes.back();
      const spot::MwNode& tn = t.node(cur);
      const auto kids = t.children(cur);
      std::string seat;
      if (const size_t colon = st.find(':'); colon != std::string::npos) {
        seat = st.substr(0, colon);
        st = st.substr(colon + 1);
      }
      if (tn.kind == gs::NodeKind::kChance) {
        const auto c = st.size() > 1 && st[0] == 'D' ? parse_cards(std::string_view(st).substr(1)) : std::nullopt;
        if (!seat.empty() || !c || c->size() != 1) {
          err = {c && c->size() > 1 ? Code::kNotFound : Code::kInvalidArgument,
                 c && c->size() > 1 ? "the turn and the river deal one card" : "malformed step", step};
          return fail(w);
        }
        if (std::find(w.board.begin(), w.board.end(), (*c)[0]) != w.board.end()) {
          err = {Code::kNotFound, "the card is already on the board", step};
          return fail(w);
        }
        w.board.push_back((*c)[0]);
        w.nodes.push_back(kids[0]);
        w.nboard.push_back(uint8_t(w.board.size()));
        w.paths.push_back(next_path(w.paths.back(), "D" + card_string((*c)[0])));
        continue;
      }
      if (!st.empty() && st[0] == 'D') {
        err = {Code::kNotFound, "not a chance node", step};
        return fail(w);
      }
      if (tn.kind != gs::NodeKind::kDecision) {
        err = {Code::kNotFound, "no action after a terminal", step};
        return fail(w);
      }
      if (!seat.empty() && seat != spot_.ms.seat_id[tn.player]) {
        err = {Code::kInvalidArgument, "seat prefix does not match the actor", step};
        return fail(w);
      }
      int32_t next = -1;
      for (size_t a = 0; a < kids.size(); ++a)
        if (to_string(t.node(kids[a]).action) == st) next = int32_t(kids[a]);
      if (next < 0) {
        const bool well_formed = st == "F" || st == "X" || st == "C" ||
                                 ((st[0] == 'R' || st[0] == 'A' || st[0] == 'B') && st.size() > 1 &&
                                  std::all_of(st.begin() + 1, st.end(), [](char ch) { return ch >= '0' && ch <= '9'; }));
        err = {well_formed ? Code::kNotFound : Code::kInvalidArgument, well_formed ? "no such action" : "malformed step",
               step};
        return fail(w);
      }
      w.nodes.push_back(uint32_t(next));
      w.nboard.push_back(w.nboard.back());
      w.paths.push_back(next_path(w.paths.back(), st));
    }
    return w;
  }
  static std::string next_path(const std::string& prev, const std::string& step) {
    return prev == "-" ? step : prev + "/" + step;
  }
  CardMask board_mask(const Walk& w, size_t i) const {
    CardMask m = 0;
    for (size_t b = 0; b < w.nboard[i]; ++b) m |= card_bit(w.board[b]);
    return m;
  }
  bool is_decision(const Walk& w, size_t i) const { return mt().node(w.nodes[i]).kind == gs::NodeKind::kDecision; }
  int actor_of(const Walk& w, size_t i) const { return is_decision(w, i) ? mt().node(w.nodes[i]).player : -1; }
  int taken(const Walk& w, size_t i) const {
    const auto kids = mt().children(w.nodes[i]);
    return int(std::find(kids.begin(), kids.end(), w.nodes[i + 1]) - kids.begin());
  }
  void init_street_base() {
    const spot::MultiwayTree& t = mt();
    street_base_.assign(t.size(), {});
    for (uint32_t i = 0; i < t.size(); ++i) {
      const spot::MwNode& n = t.node(i);
      if (n.parent < 0 || t.node(uint32_t(n.parent)).kind == gs::NodeKind::kChance) street_base_[i] = n.commit;
      else street_base_[i] = street_base_[size_t(n.parent)];
    }
  }

  // Per-query cache of strategy rows (actions x 1326) and buckets along a walk.
  struct LineEval {
    explicit LineEval(const Walk& walk) : w(walk), strat(walk.size()), buckets(walk.size()) {}
    const Walk& w;
    std::vector<std::vector<float>> strat;
    std::vector<std::vector<uint16_t>> buckets;
  };
  const std::vector<uint16_t>& buckets_at(LineEval& ev, size_t i) const {
    std::vector<uint16_t>& b = ev.buckets[i];
    if (b.empty()) {
      b.assign(kNumCombos, cardabs::kNoBucket);
      bk_->board_buckets(std::span<const Card>(ev.w.board.data(), ev.w.nboard[i]), b);
    }
    return b;
  }
  const std::vector<float>& strat_at(LineEval& ev, size_t i) const {
    std::vector<float>& out = ev.strat[i];
    if (!out.empty()) return out;
    const uint32_t node = ev.w.nodes[i];
    const size_t k = mt().node(node).num_children;
    out.assign(k * kNumCombos, 0.f);
    const std::vector<uint16_t>& bk = buckets_at(ev, i);
    const uint32_t B = bk_->buckets(game_->street_slot(node));
    std::vector<double> rows(size_t(B) * k, 0.0);
    std::vector<uint8_t> done(B, 0);
    for (int c = 0; c < kNumCombos; ++c) {
      const uint16_t b = bk[size_t(c)];
      if (b == cardabs::kNoBucket) continue;
      if (!done[b]) {
        row(node, b, rows.data() + size_t(b) * k);
        done[b] = 1;
      }
      for (size_t a = 0; a < k; ++a) out[a * kNumCombos + size_t(c)] = float(rows[size_t(b) * k + a]);
    }
    return out;
  }
  // Seat's reach per combo at line node `upto`: range weight x its own strategy along the line, 0 on the board.
  std::vector<float> reach(LineEval& ev, size_t upto, int seat) const {
    const Walk& w = ev.w;
    const auto& wt = spot_.ms.ranges[size_t(seat)].weights();
    std::vector<float> r(wt.begin(), wt.end());
    for (size_t i = 0; i < upto; ++i) {
      if (actor_of(w, i) != seat) continue;
      const std::vector<float>& st = strat_at(ev, i);
      const size_t a = size_t(taken(w, i));
      for (int c = 0; c < kNumCombos; ++c) r[size_t(c)] *= st[a * kNumCombos + size_t(c)];
    }
    const CardMask bm = board_mask(w, upto);
    for (int c = 0; c < kNumCombos; ++c)
      if (combo_mask(c) & bm) r[size_t(c)] = 0.f;
    return r;
  }
  std::vector<double> action_freq(LineEval& ev, size_t i, const std::vector<float>& r) const {
    const size_t k = mt().node(ev.w.nodes[i]).num_children;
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
  // Display chips (the spot's units) of an amount in engine chips.
  int64_t disp(double engine_chips) const { return int64_t(std::llround(engine_chips * spot_.ms.chip_unit)); }
  api::Action action_of(uint32_t node, int a) const {
    const spot::MultiwayTree& t = mt();
    const auto& base = street_base_[node];
    const spot::MwNode& n = t.node(node);
    const spot::MwNode& c = t.node(t.children(node)[size_t(a)]);
    const int actor = n.player;
    const int64_t sc_actor = n.commit[size_t(actor)] - base[size_t(actor)];
    int64_t sc_opp = 0;
    for (int k = 0; k < P; ++k)
      if (k != actor) sc_opp = std::max<int64_t>(sc_opp, n.commit[size_t(k)] - base[size_t(k)]);
    const int64_t pot = t.pot(node), to_call = sc_opp - sc_actor;
    api::Action x;
    x.seat = actor;
    x.total_commit = disp(double(c.commit[size_t(actor)]));
    x.token = to_string(c.action);
    switch (c.action.kind) {
      case gs::ActionKind::kFold:
        x.kind = ActionKind::kFold;
        x.street_to = disp(double(sc_actor));
        x.label = "Fold";
        break;
      case gs::ActionKind::kCheck:
        x.kind = ActionKind::kCheck;
        x.street_to = disp(double(sc_actor));
        x.label = "Check";
        break;
      case gs::ActionKind::kCall:
        x.kind = ActionKind::kCall;
        x.street_to = disp(double(c.commit[size_t(actor)] - base[size_t(actor)]));  // all-in for less: its stack
        x.label = "Call";
        break;
      default: {
        x.kind = c.action.kind == gs::ActionKind::kBet     ? ActionKind::kBet
                 : c.action.kind == gs::ActionKind::kRaise ? ActionKind::kRaise
                                                           : ActionKind::kAllIn;
        x.street_to = disp(double(c.action.amount));
        if (to_call > 0) x.pot_fraction = double(c.action.amount) / double(pot + to_call);
        else x.pot_fraction = pot > 0 ? double(c.action.amount - sc_actor) / double(pot) : 0;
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
  api::NodeHeader header(LineEval& ev, size_t i, bool line_freq) const {
    const Walk& w = ev.w;
    const uint32_t node = w.nodes[i];
    const spot::MwNode& tn = mt().node(node);
    api::NodeHeader h;
    h.path = w.paths[i];
    h.kind = tn.kind == gs::NodeKind::kDecision ? api::NodeKind::kDecision
             : tn.kind == gs::NodeKind::kChance ? api::NodeKind::kChance
             : tn.kind == gs::NodeKind::kFold   ? api::NodeKind::kTerminalFold
                                                : api::NodeKind::kTerminalShowdown;
    h.street = api::Street(street_index(tn.street) + 1);
    h.actor = actor_of(w, i);
    for (size_t b = 0; b < w.nboard[i]; ++b) h.board.push_back(w.board[b]);
    // The contested pot (without uncalled chips, as a blueprint's three-way header).
    h.pot = disp(double(mt().pot(node) - mt().uncalled(node)));
    for (int s = 0; s < P; ++s) {
      h.stacks.push_back(int64_t(std::llround(spot_.ms.stack[size_t(s)])) - disp(double(tn.commit[size_t(s)])));
      h.committed.push_back(int64_t(std::llround(spot_.ms.committed[size_t(s)])) + disp(double(tn.commit[size_t(s)])));
    }
    if (tn.kind == gs::NodeKind::kDecision) {
      for (int a = 0; a < tn.num_children; ++a) h.actions.push_back(action_of(node, a));
      h.action_freq = action_freq(ev, i, reach(ev, i, tn.player));
      if (i + 1 < w.size()) h.taken = taken(w, i);
    }
    if (line_freq) {
      double f = 1;
      for (size_t k = 0; k < i; ++k)
        if (is_decision(w, k)) f *= action_freq(ev, k, reach(ev, k, actor_of(w, k)))[size_t(taken(w, k))];
      h.line_freq = f;
    }
    return h;
  }

  // ---- Values: sampled per seat and combo (Pio convention: chips won from the pot as it stands, a fold 0).
  // Deals: each seat's combo in proportion to its reach at the node, card conflicts rejected (true card removal,
  // folded seats' cards dead), the remaining board cards uniform; below the node the policy is played out by
  // sampling one action per decision (unbiased). At a decision every action is also played out per deal for the
  // actor's action values. Up to value_deals deals within value_seconds.
  struct Values {
    std::vector<double> ev, se, aev, ase;  // P x 1326, A x 1326 (NaN: no sample)
    // Range averages over the joint deals (card removal included; combos without a sample count too): per seat,
    // and per action of the actor (deals weighted by the actor's probability of the action).
    std::vector<double> seat, action;
  };
  void playout(uint32_t node, nlhe::FlopGame::Deal& d, mccfr::RngStream& rng, std::array<double, P>& u) const {
    const mccfr::PublicTree& pt = game_->tree();
    for (;;) {
      const mccfr::PublicNode& pn = pt.nodes[node];
      if (pn.kind == mccfr::NodeKind::kTerminal) {
        for (int s = 0; s < P; ++s) u[size_t(s)] = game_->utility(node, s, d);
        return;
      }
      if (pn.kind == mccfr::NodeKind::kChance) {
        node = pt.child(node, 0);
        continue;
      }
      double rw[mccfr::kMaxActions];
      row(node, game_->infoset_class(node, d), rw);
      double x = rng.uniform();
      uint32_t pick = 0;
      for (uint32_t a = 0; a < pn.num_children; ++a) {
        if (!(rw[a] > 0)) continue;
        pick = a;
        x -= rw[a];
        if (x < 0) break;
      }
      node = pt.child(node, pick);
    }
  }
  const Values& values_at(LineEval& le) {
    const Walk& w = le.w;
    const std::string key = w.paths.back();
    auto it = value_cache_.find(key);
    if (it != value_cache_.end()) return it->second;
    const size_t last = w.size() - 1;
    const uint32_t node = w.nodes[last];
    const spot::MwNode& tn = mt().node(node);
    const int A = tn.kind == gs::NodeKind::kDecision ? tn.num_children : 0;
    const int actor = A > 0 ? int(tn.player) : -1;
    const mccfr::PublicTree& pt = game_->tree();
    // Each seat's reach and its cumulative sums for drawing.
    std::array<std::vector<uint16_t>, P> combos;
    std::array<std::vector<double>, P> cum;
    for (int s = 0; s < P; ++s) {
      const auto r = reach(le, last, s);
      double run = 0;
      for (int c = 0; c < kNumCombos; ++c)
        if (r[size_t(c)] > 0) {
          run += r[size_t(c)];
          combos[size_t(s)].push_back(uint16_t(c));
          cum[size_t(s)].push_back(run);
        }
    }
    std::vector<double> s0(size_t(P) * kNumCombos, 0.0), s1 = s0, s2 = s0;
    std::vector<double> a0(size_t(A) * kNumCombos, 0.0), a1 = a0, a2 = a0;
    std::vector<double> seat_sum(P, 0.0), act_w(size_t(A), 0.0), act_sum(size_t(A), 0.0);
    double deals = 0;
    const std::vector<float>* strat = A > 0 ? &strat_at(le, last) : nullptr;
    Values out;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    bool reachable = true;
    for (int s = 0; s < P; ++s) reachable = reachable && !combos[size_t(s)].empty();
    if (reachable) {
      const auto t0 = std::chrono::steady_clock::now();
      mccfr::RngStream rng(opts_.trainer.seed + 104729, std::hash<std::string>{}(key), 0, mccfr::RngPurpose::kValuePass);
      const int64_t budget = std::max<int64_t>(1, std::min<int64_t>(opts_.value_deals, int64_t(1) << 18));
      const CardMask bm = board_mask(w, last);
      const size_t nb = w.nboard[last];
      int64_t misses = 0;
      std::array<double, P> paid{};
      for (int s = 0; s < P; ++s) paid[size_t(s)] = game_->paid_at(node, s);
      for (int64_t k = 0; k < budget; ++k) {
        if ((k & 1023) == 1023 && opts_.value_seconds > 0 &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > opts_.value_seconds)
          break;
        nlhe::FlopGame::Deal d{};
        CardMask used = bm;
        bool ok = true;
        for (int s = 0; s < P && ok; ++s) {
          const auto& cs = cum[size_t(s)];
          const double x = rng.uniform() * cs.back();
          size_t i = size_t(std::upper_bound(cs.begin(), cs.end(), x) - cs.begin());
          if (i >= cs.size()) i = cs.size() - 1;
          const uint16_t c = combos[size_t(s)][i];
          if (combo_mask(c) & used) ok = false;
          used |= combo_mask(c);
          d.combo[size_t(s)] = c;
          d.hole[size_t(s)] = combo_hole(c);
        }
        if (!ok) {
          if (++misses > (int64_t(1) << 22)) break;  // the ranges almost never deal together here
          --k;
          continue;
        }
        std::copy(w.board.begin(), w.board.begin() + std::ptrdiff_t(nb), d.board.begin());
        for (size_t b = nb; b < 5; ++b) {
          Card c;
          do {
            c = Card(rng.below(kNumCards));
          } while ((used >> c) & 1);
          used |= card_bit(c);
          d.board[b] = c;
        }
        std::array<double, P> u{};
        playout(node, d, rng, u);
        deals += 1;
        for (int s = 0; s < P; ++s) {
          const size_t j = size_t(s) * kNumCombos + d.combo[size_t(s)];
          const double v = u[size_t(s)] + paid[size_t(s)];
          s0[j] += 1;
          s1[j] += v;
          s2[j] += v * v;
          seat_sum[size_t(s)] += v;
        }
        for (int a = 0; a < A; ++a) {
          std::array<double, P> ua{};
          playout(pt.child(node, uint32_t(a)), d, rng, ua);
          const size_t j = size_t(a) * kNumCombos + d.combo[size_t(actor)];
          const double v = ua[size_t(actor)] + paid[size_t(actor)];
          a0[j] += 1;
          a1[j] += v;
          a2[j] += v * v;
          const double pa = (*strat)[size_t(a) * kNumCombos + d.combo[size_t(actor)]];
          act_w[size_t(a)] += pa;
          act_sum[size_t(a)] += pa * v;
        }
      }
    }
    const auto finish = [&](const std::vector<double>& n0, const std::vector<double>& n1, const std::vector<double>& n2,
                            std::vector<double>& m, std::vector<double>& se) {
      m.assign(n0.size(), nan);
      se.assign(n0.size(), nan);
      for (size_t j = 0; j < n0.size(); ++j) {
        if (!(n0[j] > 0)) continue;
        m[j] = n1[j] / n0[j];
        se[j] = n0[j] >= 32 ? std::sqrt(std::max(0.0, n2[j] / n0[j] - m[j] * m[j]) / n0[j])
                           : std::numeric_limits<double>::infinity();
      }
    };
    finish(s0, s1, s2, out.ev, out.se);
    finish(a0, a1, a2, out.aev, out.ase);
    out.seat.assign(P, 0.0);
    out.action.assign(size_t(A), 0.0);
    for (int s = 0; s < P; ++s) out.seat[size_t(s)] = deals > 0 && !((tn.folded >> s) & 1) ? seat_sum[size_t(s)] / deals : 0;
    for (int a = 0; a < A; ++a) out.action[size_t(a)] = act_w[size_t(a)] > 0 ? act_sum[size_t(a)] / act_w[size_t(a)] : 0;
    // Folded seats: exactly 0 (they lost what they put in).
    for (int s = 0; s < P; ++s)
      if ((tn.folded >> s) & 1)
        for (int c = 0; c < kNumCombos; ++c) {
          out.ev[size_t(s) * kNumCombos + size_t(c)] = 0;
          out.se[size_t(s) * kNumCombos + size_t(c)] = 0;
        }
    if (value_cache_.size() >= 256) value_cache_.clear();
    return value_cache_.emplace(key, std::move(out)).first->second;
  }

  void fill(LineEval& le, const NodeQuery& q, NodeView& v) {
    const Walk& w = le.w;
    const size_t last = w.size() - 1;
    const spot::MwNode& tn = mt().node(w.nodes[last]);
    const size_t N = size_t(kNumCombos);
    v.header = header(le, last, (q.fields & api::kLineFreq) != 0);
    const char* roles[P] = {"OOP", "MID", "IP"};
    for (int s = 0; s < P; ++s) v.seats.push_back({s, spot_.ms.seat_id[size_t(s)], roles[s]});
    v.resolved_path = w.paths[last];
    v.iteration = iteration();
    v.values_iteration = values_iteration_;
    v.values_stale = values_iteration_ < v.iteration;
    v.values_estimated = true;
    std::array<bool, P> live{};
    for (int s = 0; s < P; ++s) {
      v.pot_seats.push_back(s);  // UA4 (gui_contracts.md §4.21): the pot's seats, folded ones included
      live[size_t(s)] = !((tn.folded >> s) & 1);
      if (live[size_t(s)]) v.live_seats.push_back(s);
    }
    v.flags.abstracted = true;
    v.flags.runouts = false;
    v.flags.pot_players = P;
    if (q.fields & api::kCategories) classify_into(v.header.board, v.made_category, v.draw_flags);
    std::vector<float> rch(size_t(P) * N);
    v.present.assign(size_t(P) * N, 0);
    for (int s = 0; s < P; ++s) {
      const auto r = reach(le, last, s);
      std::copy(r.begin(), r.end(), rch.begin() + std::ptrdiff_t(size_t(s) * N));
      for (size_t c = 0; c < N; ++c) v.present[size_t(s) * N + c] = r[c] > 0;
    }
    if (q.fields & api::kReach) v.reach = rch;
    const int A = tn.kind == gs::NodeKind::kDecision ? tn.num_children : 0;
    const int actor = A > 0 ? int(tn.player) : -1;
    std::vector<float> strat;
    if (A > 0) {
      strat = strat_at(le, last);
      for (size_t c = 0; c < N; ++c)
        if (!v.present[size_t(actor) * N + c])
          for (int a = 0; a < A; ++a) strat[size_t(a) * N + c] = 0.f;
      if (q.fields & api::kStrategy) {
        v.strategy = strat;
        v.bucket = buckets_at(le, last);
      }
    }
    const bool want_values = values_iteration_ > 0 && (q.fields & (api::kValues | api::kActionValues)) != 0;
    std::vector<float> ev(size_t(P) * N, 0.f), aev;
    const Values* vals_p = want_values ? &values_at(le) : nullptr;
    if (want_values) {
      const Values& vals = *vals_p;
      const auto f = [](double x) { return std::isfinite(x) ? float(x) : std::numeric_limits<float>::infinity(); };
      std::vector<float> ev_se(size_t(P) * N, 0.f);
      for (size_t i = 0; i < ev.size(); ++i) {
        if (!v.present[i]) continue;
        const double x = vals.ev[i];
        ev[i] = std::isfinite(x) ? float(x) : 0.f;
        ev_se[i] = std::isfinite(x) ? f(vals.se[i]) : std::numeric_limits<float>::infinity();
      }
      if (q.fields & api::kValues) {
        v.ev = ev;
        v.ev_se = std::move(ev_se);
      }
      if (A > 0) {
        aev.assign(size_t(A) * N, 0.f);
        std::vector<float> aev_se(size_t(A) * N, 0.f);
        for (int a = 0; a < A; ++a)
          for (size_t c = 0; c < N; ++c) {
            if (!v.present[size_t(actor) * N + c]) continue;
            const double x = vals.aev[size_t(a) * N + c];
            aev[size_t(a) * N + c] = std::isfinite(x) ? float(x) : 0.f;
            aev_se[size_t(a) * N + c] =
                std::isfinite(x) ? f(vals.ase[size_t(a) * N + c]) : std::numeric_limits<float>::infinity();
          }
        if (q.fields & api::kActionValues) {
          v.action_ev = aev;
          v.action_ev_se = std::move(aev_se);
        }
      }
    }
    // UA4 (gui_contracts.md §4.21): the live seats' joint weights (the other two seats' hands, a folded hand dead but
    // holding its cards) and, with kEquity, their three-way showdown equity, cached per node. Only where two or more
    // seats still contest the pot (after two folds there is no showdown: none of it, as MC14) and only when the
    // query reads them: kMatchups, kEquity, or a decision's card-removal frequencies (the joint weights alone are
    // cheap; the runouts run only for kEquity).
    int nlive = 0;
    for (int s = 0; s < P; ++s) nlive += live[size_t(s)];
    const bool contested = nlive >= 2;
    const bool want_pot3 = contested && ((q.fields & (api::kEquity | api::kMatchups)) != 0 || A > 0);
    const bool want_equity = want_pot3 && (q.fields & api::kEquity) != 0;
    const PotEquity3* pe = want_pot3 ? &pot3_at(w, rch, live, want_equity) : nullptr;
    std::vector<double> wgt(size_t(P) * N, 0.0);
    if (pe) {
      std::vector<float> match(size_t(P) * N, 0.f);
      for (int s = 0; s < P; ++s) {
        if (!live[size_t(s)]) continue;
        for (size_t c = 0; c < N; ++c) {
          match[size_t(s) * N + c] = pe->matchups[size_t(s)][c];
          wgt[size_t(s) * N + c] = double(rch[size_t(s) * N + c]) * pe->matchups[size_t(s)][c];
        }
      }
      if (q.fields & api::kMatchups) v.matchups = std::move(match);
    }
    if (want_equity) {
      v.equity.assign(size_t(P) * N, 0.f);
      for (int s = 0; s < P; ++s)
        if (live[size_t(s)] && !pe->equity[size_t(s)].empty())
          std::copy(pe->equity[size_t(s)].begin(), pe->equity[size_t(s)].end(),
                    v.equity.begin() + std::ptrdiff_t(size_t(s) * N));
    }
    const double pot = double(v.header.pot);
    const bool fresh_eqr = want_equity && want_values && (q.fields & api::kValues) != 0 && !v.values_stale && pot > 0;
    if (fresh_eqr) {  // nodeview.md §5: ev / (equity x pot), 0 where the equity is 0
      v.eqr.assign(size_t(P) * N, 0.f);
      for (size_t i = 0; i < v.eqr.size(); ++i)
        v.eqr[i] = v.equity[i] > 0 ? float(double(ev[i]) / (double(v.equity[i]) * pot)) : 0.f;
    }
    // Range-level aggregates: combos by reach; values from the joint deals; equity by the joint weights (the same
    // joint distribution the deals are drawn from).
    for (int s = 0; s < P; ++s) {
      double combos = 0, wsum = 0, eqs = 0;
      for (size_t c = 0; c < N; ++c) {
        combos += rch[size_t(s) * N + c];
        wsum += wgt[size_t(s) * N + c];
        if (want_equity) eqs += wgt[size_t(s) * N + c] * v.equity[size_t(s) * N + c];
      }
      v.seat_combos.push_back(combos);
      if (want_values) v.seat_ev.push_back(vals_p->seat[size_t(s)]);
      const double seq = wsum > 0 ? eqs / wsum : 0;
      if (want_equity) v.seat_equity.push_back(seq);
      if (fresh_eqr) v.seat_eqr.push_back(seq > 0 ? vals_p->seat[size_t(s)] / (seq * pot) : 0);
    }
    if (A > 0) {
      const double tot = v.seat_combos[size_t(actor)];
      double wtot = 0;
      for (size_t c = 0; c < N; ++c) wtot += wgt[size_t(actor) * N + c];
      for (int a = 0; a < A; ++a) {
        double cmb = 0, wcmb = 0;
        for (size_t c = 0; c < N; ++c) {
          cmb += double(rch[size_t(actor) * N + c]) * strat[size_t(a) * N + c];
          wcmb += wgt[size_t(actor) * N + c] * strat[size_t(a) * N + c];
        }
        v.action_combos.push_back(cmb);
        v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
        v.action_freq_real.push_back(wtot > 0 ? wcmb / wtot : 0);  // UA4: card-removal weighted
        if (want_values) v.action_ev_avg.push_back(vals_p->action[size_t(a)]);
      }
    }
  }

  // UA4: the pot's joint weights and (when asked) three-way showdown equity, cached by node path for the current
  // strategy snapshot. The runouts of a flop node (1,176 a live seat) run on the training pool between batches, or on
  // a pool of the opened file's own.
  const PotEquity3& pot3_at(const Walk& w, const std::vector<float>& rch, const std::array<bool, P>& live,
                            bool equity) {
    const std::string key = w.paths[w.size() - 1];
    if (pot3_iteration_ != iteration() || pot3_cache_.size() >= 256) {
      pot3_cache_.clear();
      pot3_iteration_ = iteration();
    }
    auto it = pot3_cache_.find(key);
    const auto has_equity = [&](const PotEquity3& p) {
      for (int s = 0; s < P; ++s)
        if (live[size_t(s)] && p.equity[size_t(s)].empty()) return false;
      return true;
    };
    if (it != pot3_cache_.end() && (!equity || has_equity(it->second))) return it->second;
    const size_t nb = w.nboard[w.size() - 1];
    ThreadPool* pool = pool_.get();
    if (equity && !pool) {
      if (!equity_pool_)
        equity_pool_ = std::make_unique<ThreadPool>(
            ThreadPoolOptions{int(std::max(1u, std::min(8u, std::thread::hardware_concurrency()))), 0, qos_for(perf_)});
      pool = equity_pool_.get();
    }
    const std::array<std::span<const float, kNumCombos>, 3> r = {
        std::span<const float, kNumCombos>(rch.data(), kNumCombos),
        std::span<const float, kNumCombos>(rch.data() + size_t(kNumCombos), kNumCombos),
        std::span<const float, kNumCombos>(rch.data() + 2 * size_t(kNumCombos), kNumCombos)};
    PotEquity3 pe = pot_equity3(std::span<const Card>(w.board.data(), nb), r, live, equity ? pool : nullptr, equity);
    if (it != pot3_cache_.end()) {
      it->second = std::move(pe);
      return it->second;
    }
    return pot3_cache_.emplace(key, std::move(pe)).first->second;
  }

  bool loaded_;
  Spot spot_;
  Options opts_;
  std::shared_ptr<const nlhe::Bucketing> bk_;
  std::string abs_json_;
  std::unique_ptr<nlhe::FlopGame> game_;
  std::unique_ptr<ThreadPool> pool_;
  std::unique_ptr<mccfr::Trainer<nlhe::FlopGame>> trainer_;
  std::vector<std::array<int32_t, spot::kMwMaxPlayers>> street_base_;
  api::Performance perf_ = api::Performance::kBalanced;
  uint64_t memory_ = 0;
  uint64_t metric_deals_used_ = 0;
  std::vector<double> values_;  // per seat: the last measured value (chips relative to the root)
  api::MetricVec last_metrics_;
  uint32_t values_iteration_ = 0;
  std::map<std::string, Values> value_cache_;
  std::map<std::string, PotEquity3> pot3_cache_;  // UA4: per node path, for the strategy at pot3_iteration_
  uint32_t pot3_iteration_ = 0;
  std::unique_ptr<ThreadPool> equity_pool_;  // UA4: an opened file's pool for equity runouts (no training pool)
  std::string parent_id_;
  // Loaded files
  std::unique_ptr<Flop3File> loaded_file_;
  std::array<std::vector<float>, 3> loaded_values_;
  std::vector<uint64_t> loaded_offset_;
  std::string loaded_mode_, loaded_provenance_, loaded_summary_, loaded_state_, loaded_id_;
  uint32_t loaded_iteration_ = 0;
};

}  // namespace

bool is_three_way_postflop_spot(const std::string& spot_json) {
  const spot::CheckResult r = spot::check(spot_json);
  return r.multiway && !r.legacy && !r.preflop_rooted;
}

std::unique_ptr<session::SolveBackend> make_flop3_backend() { return std::make_unique<Flop3Backend>(false); }

std::unique_ptr<session::SolveBackend> open_flop3_solution(const std::string& path, api::Status& out,
                                                           const std::string& abstraction_file) {
  out = {};
  try {
    auto b = std::make_unique<Flop3Backend>(true);
    b->load(path, abstraction_file);
    return b;
  } catch (const BuildError& e) {
    out = {e.code(), e.what(), ""};
  } catch (const FormatError& e) {
    out = {Code::kFormat, e.what(), ""};
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "out of memory while opening", ""};
  } catch (const std::invalid_argument& e) {
    out = {Code::kFormat, e.what(), ""};
  } catch (const std::exception& e) {
    out = {Code::kIo, e.what(), ""};
  }
  return nullptr;
}

}  // namespace gs::mccfr_engine
