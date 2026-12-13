// MC11c step 2: the full-width trainer behind converge::ConvergeTrainer, and the harness's setup of it per game
// (converge_fw.hpp).
#include "mccfr_engine/converge_fw.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>

#include "mccfr_engine/fw_engines.hpp"
#include "mccfr_engine/hu_flops_eval.hpp"

namespace gs::mccfr::nlhe::converge {

namespace {

class FullWidthCore final : public FwCore {
 public:
  FullWidthCore(const rules::PreflopTree& tree, GameSettings settings, pushfold::ClassTables tables, FwOptions o)
      : t_(tree, std::move(settings), std::move(tables), std::move(o)) {}
  void iterate(int64_t n) override { t_.iterate(n); }
  int64_t iterations() const override { return t_.iterations(); }
  std::vector<double> average_profile() const override { return t_.average_profile(); }
  bool has_postflop() const override { return t_.has_postflop(); }
  std::vector<float> average_postflop() const override { return t_.average_postflop(); }
  const FullWidthTrainer* trainer() const override { return &t_; }

 private:
  FullWidthTrainer t_;
};

class FwTrainer final : public ConvergeTrainer {
 public:
  FwTrainer(std::unique_ptr<FwCore> core, int64_t per_step, const PreflopGame* game)
      : c_(std::move(core)), per_step_(std::max<int64_t>(per_step, 1)), game_(game) {
    if (!c_) throw std::invalid_argument("make_fw_trainer: no trainer");
    if (c_->has_postflop() && !game_) throw std::invalid_argument("make_fw_trainer: a postflop game needs `game`");
  }
  std::string name() const override { return "fw"; }
  void step() override { c_->iterate(per_step_); }
  uint64_t iterations() const override { return uint64_t(c_->iterations()); }
  std::vector<double> preflop_profile() const override { return c_->average_profile(); }
  const PostflopPolicy* postflop() override {
    if (!c_->has_postflop()) return nullptr;
    snap_ = TablePolicy(*game_, c_->average_postflop());
    return &snap_;
  }
  double proxy_mbb() const override { return std::numeric_limits<double>::quiet_NaN(); }
  const FwCore& core() const { return *c_; }

 private:
  std::unique_ptr<FwCore> c_;
  int64_t per_step_;
  const PreflopGame* game_;
  TablePolicy snap_;
};

std::string mb(uint64_t bytes) {
  char b[32];
  std::snprintf(b, sizeof b, "%.1f MB", double(bytes) / 1e6);
  return b;
}

const char* avg_mode_name(TiedAverageMode mode) {
  switch (mode) {
    case TiedAverageMode::kLegacyUnweighted: return "legacy";
    case TiedAverageMode::kLinear: return "linear";
    case TiedAverageMode::kDcfrWeighted: return "dcfr";
    case TiedAverageMode::kReachWeighted: return "reach";
  }
  return "?";
}

}  // namespace

std::unique_ptr<ConvergeTrainer> make_fw_trainer(const rules::PreflopTree& tree, GameSettings settings,
                                                 pushfold::ClassTables tables, FwOptions options, int64_t per_step,
                                                 const PreflopGame* game) {
  return make_fw_trainer(
      std::make_unique<FullWidthCore>(tree, std::move(settings), std::move(tables), std::move(options)), per_step,
      game);
}

std::unique_ptr<ConvergeTrainer> make_fw_trainer(std::unique_ptr<FwCore> core, int64_t per_step,
                                                 const PreflopGame* game) {
  return std::make_unique<FwTrainer>(std::move(core), per_step, game);
}

const FullWidthTrainer* full_width_of(const ConvergeTrainer& t) {
  const auto* fw = dynamic_cast<const FwTrainer*>(&t);
  return fw ? fw->core().trainer() : nullptr;
}

const char* fw_game_name(FwGame g) {
  switch (g) {
    case FwGame::kClass: return "class";
    case FwGame::kFlopSet: return "flop-set";
    case FwGame::kFull: return "full";
  }
  return "?";
}

FwOptions fw_options(FwGame game, const FwArgs& a, uint64_t seed, std::vector<GameSettings::Flop> all_flops) {
  auto bad = [](const std::string& why) { throw std::invalid_argument("--trainer fw: " + why); };
  FwOptions o;
  if (a.preflop == "dcfr") o.preflop.algorithm = pushfold::Algorithm::kDcfr;
  else if (a.preflop == "cfr+") o.preflop.algorithm = pushfold::Algorithm::kCfrPlus;
  else bad("--fw-preflop dcfr|cfr+, not " + a.preflop);
  if (a.postflop_avg == "legacy") {
    o.postflop.average_mode = TiedAverageMode::kLegacyUnweighted;
    o.postflop.dcfr.gamma = 3.0;
    o.postflop.dcfr.reset_at_powers_of_4 = true;
  } else if (a.postflop_avg == "linear") {
    o.postflop.average_mode = TiedAverageMode::kLinear;
    o.postflop.dcfr.reset_at_powers_of_4 = false;
  } else if (a.postflop_avg == "dcfr") {
    o.postflop.average_mode = TiedAverageMode::kDcfrWeighted;
    o.postflop.dcfr.gamma = 2.0;
    o.postflop.dcfr.reset_at_powers_of_4 = false;
  } else if (a.postflop_avg == "reach") {
    o.postflop.average_mode = TiedAverageMode::kReachWeighted;
    o.postflop.dcfr.gamma = 2.0;
    o.postflop.dcfr.reset_at_powers_of_4 = false;
  } else {
    bad("--fw-postflop-avg legacy|linear|dcfr|reach, not " + a.postflop_avg);
  }
  if (a.backend != "cpu" && a.backend != "hybrid") bad("--backend cpu|hybrid, not " + a.backend);
  if (!fw_backend_available(a.backend)) bad("this build has no GPU device (--backend " + a.backend + ")");
  if (!(a.gpu_fraction <= 1) || !(a.gpu_memory_gb >= 0) || !std::isfinite(a.gpu_memory_gb))
    bad("--gpu-fraction in [0, 1], --gpu-memory-gb >= 0");
  if (a.backend != "hybrid" && (a.gpu_fraction >= 0 || a.gpu_memory_gb > 0))
    bad("--gpu-fraction and --gpu-memory-gb need --backend hybrid");
  if (a.flops_per_iteration < 0 || a.resident < 0) bad("--flops-per-iter and --resident must be >= 0");
  if (game == FwGame::kClass && (a.flops_per_iteration > 0 || a.resident > 0))
    bad("--flops-per-iter and --resident apply to the blueprint games (reduced, full): this game has no postflop");
  if (game == FwGame::kClass && a.backend != "cpu")
    bad("--backend, --gpu-fraction and --gpu-memory-gb apply to the blueprint games (reduced, full): this game has "
        "no postflop engines");
  if (game == FwGame::kFull) {
    if (a.flops_per_iteration <= 0 || a.resident <= 0)
      bad("--game full needs --flops-per-iter m and --resident R (full width over the 1,755 flops does not fit: "
          "mc11c.md §10.5)");
    if (all_flops.empty()) bad("--game full needs its flop set (the canonical flops)");
    o.postflop.all_flops = std::move(all_flops);
  }
  o.postflop.flops_per_iteration = a.flops_per_iteration;
  o.postflop.resident = a.resident;
  o.postflop.seed = seed;
  o.postflop.threads = a.threads;
  o.postflop.engines.backend = a.backend;
  o.postflop.engines.threads = a.threads;
  o.postflop.engines.gpu_fraction = a.gpu_fraction;
  o.postflop.engines.gpu_memory_gb = a.gpu_memory_gb;
  return o;
}

pushfold::ClassTables fw_class_tables(FwGame game, const GameSettings& settings, const pushfold::ClassTables* full_deck,
                                      ThreadPool* pool) {
  if (game == FwGame::kFlopSet) {
    if (settings.flops.empty()) throw std::invalid_argument("fw_class_tables: the flop-set game has no flops");
    return flop_set_class_tables(settings.flops, pool);
  }
  if (!full_deck || full_deck->classes == 0)
    throw std::invalid_argument(std::string("fw_class_tables: the ") + fw_game_name(game) +
                                " game needs the full deck's class tables");
  if (!settings.flops.empty())
    throw std::invalid_argument(std::string("fw_class_tables: the ") + fw_game_name(game) +
                                " game deals any flop, but the settings restrict them");
  return *full_deck;
}

std::string fw_describe(const FullWidthTrainer& t, const FwOptions& o) {
  const pushfold::ClassGame& cg = t.class_game();
  std::string s = "# fw: preflop " + std::string(pushfold::algorithm_name(o.preflop.algorithm)) + ", " +
                  std::to_string(cg.profile_size()) + " profile entries";
  if (const TiedRootValues* p = t.postflop()) {
    s += "; postflop " + std::to_string(p->roots()) + " roots x " + std::to_string(p->flops()) + " flops, ";
    s += o.postflop.flops_per_iteration > 0
             ? std::to_string(o.postflop.flops_per_iteration) + " drawn an iteration (seed " +
                   std::to_string(o.postflop.seed) + ")"
             : std::string("full width");
    s += o.postflop.resident > 0 ? ", " + std::to_string(o.postflop.resident) + " resident engines a root"
                                 : std::string(", every engine resident");
    s += "; postflop avg " + std::string(avg_mode_name(o.postflop.average_mode));
    s += "; backend " + o.postflop.engines.backend;
    if (o.postflop.engines.backend == "hybrid") {
      // The budget the engines were built with: --gpu-memory-gb, or the device's free memory at construction
      // (TiedRootValues resolves 0; 0 stays 0 on a device without its own memory: Metal).
      const FwEngineOptions& e = p->options().engines;
      char b[128];
      std::snprintf(b, sizeof b, " (gpu fraction %g, device budget %.2f GiB%s over every engine)", e.gpu_fraction,
                    e.gpu_memory_gb, o.postflop.engines.gpu_memory_gb > 0 ? "" : " = the free memory");
      s += b;
    }
    s += o.postflop.engines.threads > 0 ? ", " + std::to_string(o.postflop.engines.threads) + " threads an engine"
                                        : std::string(", hardware threads");
    s += "; tables " + mb(p->table_bytes()) + ", engines and tables " + mb(p->memory_bytes());
  } else {
    s += "; no postflop (flop roots are the class game's leaves)";
  }
  s += "; total " + mb(t.memory_bytes());
  return s;
}

}  // namespace gs::mccfr::nlhe::converge
