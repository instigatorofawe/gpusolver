#include "session/hu_backend.hpp"

#include <cstdio>
#include <stdexcept>

#include "gpusolver/build_info.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"  // GPUSOLVER_HAS_GPU_DEVICE
#include "gpusolver/thread_pool.hpp"
#include "gsol/hu_solution.hpp"
#include "session/json_lite.hpp"
#include "spot/spot.hpp"

namespace gs::session {

HuBackend::HuBackend(HuBackendOptions opts) : opts_(std::move(opts)) {
  if (!opts_.compile) opts_.compile = compile_hu_spot;
}

HuBackend::~HuBackend() = default;

#if GPUSOLVER_HAS_GPU_DEVICE
namespace {
// True if the engine options name the backend; otherwise "hybrid" is the default and the automatic rule
// (spot::auto_backend: cpu when the arena fits the CPU's cache) may pick cpu.
bool backend_given(const std::string& engine_json) {
  try {
    const json::Value v = json::parse(engine_json);
    const json::Value* b = v.is_object() ? v.opt("backend") : nullptr;
    return b && b->is_string();
  } catch (const std::exception&) {
    return false;
  }
}
}  // namespace
#endif

ThreadQos HuBackend::qos_for(api::Performance perf) {
  switch (perf) {
    case api::Performance::kBackground: return ThreadQos::kUtility;
    case api::Performance::kMax: return ThreadQos::kUserInteractive;
    case api::Performance::kBalanced: break;
  }
  return ThreadQos::kUserInitiated;
}

void HuBackend::build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) {
  nav_.reset();  // queries (hu_queries.cpp): the old tree and solver go below
  set_phase("tree");
  spot_ = opts_.compile(req.spot_json);
  eopt_ = parse_hu_engine_options(req.options.engine_json);
  for (const std::string& w : spot_.warnings) log("Warning: " + w);
  tree_ = std::make_unique<ActionTree>(spot_.config);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) {
    hands[size_t(p)] = private_hands(Range::parse(spot_.range_text[size_t(p)]), mask_of(spot_.board));
    if (hands[size_t(p)].size() == 0)
      throw std::invalid_argument("/ranges/" + spot_.seat_ids[size_t(p)] + ": no combo left on this board");
  }

  {
    // Tree statistics before the (possibly multi-second) allocation; the river board count is the layout's
    // (canonical boards with isomorphism), enumerated without building the solver.
    int river_boards = 1;
    if (spot_.board.size() < 5)
      river_boards = int(enumerate_river_boards(spot_.board, {hands[0].hands, hands[1].hands},
                                                {hands[0].weights, hands[1].weights}, eopt_.isomorphism,
                                                int(spot_.board.size()))
                             .runouts.size());
    char buf[200];
    std::snprintf(buf, sizeof buf, "Building tree... %d flop / %d turn / %d river decisions; %d river boards",
                  tree_->count(Street::kFlop, NodeKind::kDecision), tree_->count(Street::kTurn, NodeKind::kDecision),
                  tree_->count(Street::kRiver, NodeKind::kDecision), river_boards);
    log(buf);
  }

  set_phase("allocating");
  log("Allocating (" + eopt_.backend + ")...");
  perf_ = req.options.perf;
  const ThreadQos qos = qos_for(perf_);
  if (!set_current_thread_qos(qos))  // this thread is the pool's participant 0
    log("Warning: could not set the solver's thread priority");
  const int threads = req.options.threads;  // 0 = all cores
  std::string fallback;
#if GPUSOLVER_HAS_GPU_DEVICE
  bool hybrid = eopt_.backend == "hybrid";
  if (hybrid && !backend_given(req.options.engine_json)) {  // automatic choice (spot::auto_backend)
    const spot::AutoBackend a = spot::auto_backend(
        spot::arena_bytes(*tree_, spot_.board, hands, eopt_.isomorphism), {hands[0].size(), hands[1].size()},
        platform::last_level_cache_bytes(), spot::gpu_limits());
    if (!a.hybrid) log("Automatic backend: cpu (" + a.reason + ")");
    hybrid = a.hybrid;
  }
  if (hybrid) {
    try {
      if (eopt_.test_fail_hybrid) throw std::runtime_error("HybridSolver: test-induced failure");
      HybridSolverOptions o;
      o.use_isomorphism = eopt_.isomorphism;
      o.num_threads = threads;
      o.qos = qos;
      o.gpu_fraction = eopt_.gpu_fraction;
      auto h = std::make_unique<HybridSolver>(*tree_, spot_.board, hands, o);
      gpu_ = h->gpu_enabled();
      if (gpu_) {
        char buf[200];
        const int n = std::snprintf(buf, sizeof buf, "GPU: %s, %.0f%% of the river boards",
                                    h->gpu_device().c_str(), 100 * h->gpu_fraction());
        // Device memory (CUDA), which memory_bytes() (host memory) does not include.
        const size_t dev = h->gpu_buffer_bytes() - h->gpu_host_buffer_bytes();
        if (dev > 0 && n > 0 && n < int(sizeof buf))
          std::snprintf(buf + n, sizeof buf - size_t(n), ", %.0f MiB of device memory",
                        double(dev) / double(1 << 20));
        log(buf);
      }
      solver_ = std::move(h);
    } catch (const std::invalid_argument&) {
      throw;  // the spot itself is wrong: no fallback
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception& e) {
      fallback = e.what();
    }
  }
#else
  if (eopt_.backend == "hybrid") fallback = "built without a GPU backend";
#endif
  if (!solver_) {
    if (!fallback.empty()) log("hybrid unavailable (" + fallback + "); using cpu");
    CpuSolverOptions o;
    o.use_isomorphism = eopt_.isomorphism;
    o.num_threads = threads;
    o.qos = qos;
    solver_ = std::make_unique<CpuSolver>(*tree_, spot_.board, hands, o);
    gpu_ = false;
  }
  backend_name_ = solver_->backend();
  values_ = std::make_unique<ValueEvaluator>(*solver_);
  values_->reserve();  // D34: Build allocates; the value rows are part of the reported memory
  attach_navigator();  // queries (hu_queries.cpp)
  measured_it_ = UINT32_MAX;
  have_ev_ = false;
}

uint64_t HuBackend::memory_bytes() const {
  return solver_ ? uint64_t(solver_->memory_bytes()) + (values_ ? values_->memory_bytes() : 0) : 0;
}

api::Capabilities HuBackend::capabilities() const {
  api::Capabilities c;
  c.exact_values = true;
  c.exploitability = true;
  c.resumable = true;
  c.isomorphism = eopt_.isomorphism;
  c.save_modes = 1u << uint32_t(api::SaveMode::kStandard);
  return c;
}

std::string HuBackend::options_json() const {
  return std::string("{\"isomorphism\":") + (eopt_.isomorphism ? "true" : "false") +
         ",\"backend\":" + json::quote(eopt_.backend) + "}";
}

std::string HuBackend::provenance_json() const {
  std::string s = "{\"engine\":\"hu_postflop\",\"version\":" + json::quote(build_info()) +
                  ",\"backend\":" + json::quote(backend_name_) + ",\"options\":" + options_json();
  if (solver_) s += ",\"iterations\":" + std::to_string(solver_->iterations());
  return s + "}";
}

// Save hook (E7a writer): Standard only; atomic (solfile::save_standard). The provenance records the effective
// backend and the engine options as requested.
api::SaveResult HuBackend::save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) {
  if (!solver_) {
    api::SaveResult r;
    r.status = {api::Code::kInvalidArgument, "nothing to save: no solve", ""};
    return r;
  }
  return solfile::save_solve(file, mode, *solver_, eopt_.isomorphism, spot_.spot_json,
                             spot::spot_key_v1(spot_.spot_json), ctx, backend_name_, options_json());
}

void HuBackend::set_performance(api::Performance perf, int32_t threads) {
  perf_ = perf;
  const ThreadQos qos = qos_for(perf);
  set_current_thread_qos(qos);
  if (!solver_) return;
  solver_->set_num_threads(threads);  // 0 = all cores
  solver_->set_qos(qos);
}

int32_t HuBackend::threads() const { return solver_ ? solver_->num_threads() : 0; }

void HuBackend::iterate(uint32_t n) { solver_->iterate(int(n)); }

uint32_t HuBackend::iteration() const { return solver_ ? solver_->iterations() : 0; }

api::MetricVec HuBackend::measure() {
  const uint32_t it = solver_->iterations();
  if (it != measured_it_) {
    // Solver::exploitability() without a second best response: with rake the game is not zero-sum, so the
    // mean best-response gain subtracts the profile's own values (one average-strategy traversal per seat);
    // (br0 + br1) / 2 alone would be short by half the expected rake (nodeview.md §5).
    br_ = solver_->best_response_values();
    expl_chips_ = 0.5 * (br_[0] + br_[1]);
    if (solver_->tree().config().raked()) {
      const auto cur = solver_->current_values();
      expl_chips_ = 0.5 * ((br_[0] - cur[0]) + (br_[1] - cur[1]));
    }
    measured_it_ = it;
  }
  const double pot = double(spot_.config.starting_pot);
  const double chips = expl_chips_;
  api::MetricVec m = {{"exploitability_pct", 100.0 * chips / pot, it},
                      {"exploitability_chips", chips, it},
                      {"mes_seat0", br_[0] + 0.5 * pot, it},
                      {"mes_seat1", br_[1] + 0.5 * pot, it}};
  if (have_ev_) {
    m.push_back({"ev_seat0", ev_[0], ev_it_});
    m.push_back({"ev_seat1", ev_[1], ev_it_});
  }
  return m;
}

void HuBackend::value_pass() {
  values_->value_pass();
  for (int p = 0; p < 2; ++p) ev_[size_t(p)] = range_values(values_->node_values({0, 0}, p, ValueEvaluator::kValues)).ev;
  ev_it_ = values_->values_iteration();
  have_ev_ = true;
}

uint32_t HuBackend::values_iteration() const { return values_ && values_->has_values() ? values_->values_iteration() : 0; }

}  // namespace gs::session
