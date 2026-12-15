#include "session/hu_backend.hpp"

#include <cstdio>
#include <optional>
#include <stdexcept>

#include "gpusolver/build_info.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"  // GPUSOLVER_HAS_GPU_DEVICE
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/variant.hpp"
#include "gsol/hu_solution.hpp"
#include "gsol/summaries.hpp"
#include "session/json_lite.hpp"
#include "spot/spot.hpp"
#include "spot/spot_key.hpp"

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

namespace {
// MC11: the engine option "derived_from" (an object) as canonical JSON, "" when absent or null (as every engine
// option: spot::parse_engine_json). Any other value that is not an object is an error (it would be lost silently
// otherwise).
std::string derived_from_option(const std::string& engine_json) {
  if (engine_json.find("derived_from") == std::string::npos) return {};
  const solfile::json::Value v = solfile::json::parse(engine_json);
  const solfile::json::Value* d = v.is_object() ? v.find("derived_from") : nullptr;
  if (!d || d->is_null()) return {};
  if (!d->is_object()) throw std::invalid_argument("engine options: derived_from must be a JSON object");
  return solfile::json::canonical(*d);
}

// Reading a Full save to continue it (E7c): format problems fail the build with kFormat (a damaged state, a
// tree / hands / boards mismatch, malformed header fields), so Progress::error tells them from a wrong spot or
// option (kInvalidArgument). BuildError (kIo, kUnsupported) and std::bad_alloc pass through.
template <class F>
void resume_step(F&& f) {
  try {
    f();
  } catch (const BuildError&) {
    throw;
  } catch (const std::bad_alloc&) {
    throw;
  } catch (const solfile::FormatError& e) {
    throw BuildError(api::Code::kFormat, e.what());
  } catch (const solfile::json::ParseError& e) {
    throw BuildError(api::Code::kFormat, std::string("gs.sol: ") + e.what());
  } catch (const std::invalid_argument& e) {  // header field types, the stored spot
    throw BuildError(api::Code::kFormat, std::string("gs.sol: ") + e.what());
  }
}
}  // namespace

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
  eopt_ = parse_hu_engine_options(req.options.engine_json);
  parent_solution_id_.clear();
  // MC11 (gsol_format.md §3.1): the engine option "derived_from" (Solution::project's derived_from_json) is the
  // provenance.derived_from of this solve, kept as given (canonical JSON). A continued Full save keeps its own
  // unless the options name one.
  derived_from_ = derived_from_option(req.options.engine_json);
  // Continuing a Full save (Job::build_from_file, E7b): the file's spot and isomorphism, checked like a load.
  std::optional<solfile::FileInfo> resume;
  if (!eopt_.resume_file.empty()) {
    resume_step([&] {
      try {
        resume = solfile::read_info(eopt_.resume_file);
      } catch (const solfile::FormatError&) {
        throw;
      } catch (const std::bad_alloc&) {
        throw;
      } catch (const std::exception& e) {  // read_info's I/O errors
        throw BuildError(api::Code::kIo, e.what());
      }
      const solfile::json::Value* mode = resume->header.find("save_mode");
      if (!mode || !mode->is_string() || mode->as_string() != "full")
        throw BuildError(api::Code::kUnsupported,
                         "not a Full save (save_mode " +
                             (mode && mode->is_string() ? mode->as_string() : std::string("standard")) +
                             "): only Full saves can continue solving");
      eopt_.isomorphism = resume->header["layout"]["isomorphism"].as_bool("layout.isomorphism");
      if (const solfile::json::Value* id = resume->header.find("solution_id"); id && id->is_string())
        parent_solution_id_ = id->as_string();
      if (const solfile::json::Value* pv = resume->header.find("provenance"); derived_from_.empty() && pv && pv->is_object())
        if (const solfile::json::Value* df = pv->find("derived_from"); df && df->is_object())
          derived_from_ = solfile::json::canonical(*df);
      const solfile::json::Value* sp = resume->header.find("spot");
      if (!sp || !sp->is_object()) throw solfile::FormatError("gs.sol: header has no spot");
      spot_ = opts_.compile(solfile::json::canonical(*sp));
    });
  } else {
    spot_ = opts_.compile(req.spot_json);
  }
  for (const std::string& w : spot_.warnings) log("Warning: " + w);
  tree_ = std::make_unique<ActionTree>(spot_.config);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) {
    hands[size_t(p)] = private_hands(Range::parse(spot_.range_text[size_t(p)]), mask_of(spot_.board));
    if (hands[size_t(p)].size() == 0)
      throw std::invalid_argument("/seats/" + std::to_string(p) + "/range: no combo left on this board");
  }

  if (resume) {
    resume_step([&] {
      solfile::verify_tree_and_hands(*resume, *tree_, hands);
      // Restore stored bet-size provenance (E8b) if present so entered size texts survive resume/re-save.
      if (const solfile::SectionRef* tp = resume->find("tree_provenance"))
        solfile::load_tree_provenance(solfile::read_section(*resume, *tp), *tree_);
    });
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
  if (resume) {
    // The state is backend-neutral (regrets and cumulative strategies at layout offsets, the iteration): a cpu or
    // hybrid save continues on either backend (E7c; bitwise when the backend and its board split are the same).
    auto restore = [&](auto& s) {
      resume_step([&] {
        solfile::verify_boards(*resume, *tree_, s.layout());
        const uint32_t it = solfile::state_iteration(*resume);
        solfile::load_state(*resume, *tree_, s.layout(), s.state_arena());
        s.set_iterations(it);
        char buf[160];
        std::snprintf(buf, sizeof buf, "Restored the solver state at iteration %u (%s)", it, s.backend());
        log(buf);
      });
    };
    if (auto* c = dynamic_cast<CpuSolver*>(solver_.get())) restore(*c);
#if GPUSOLVER_HAS_GPU_DEVICE
    else if (auto* h = dynamic_cast<HybridSolver*>(solver_.get())) restore(*h);
#endif
    else throw std::logic_error("HuBackend: this solver cannot restore a state");
  }
  backend_name_ = solver_->backend();
  values_ = std::make_unique<ValueEvaluator>(*solver_);
  values_->reserve();  // D34: Build allocates; the value rows are part of the reported memory
  attach_navigator();  // queries (hu_queries.cpp)
  measured_it_ = UINT32_MAX;
  have_ev_ = false;
  have_gain_ = false;
  locks_json_.clear();
  if (resume) {
    // The file's node locks (E10): the state already holds them; the fix-up must go on holding them.
    if (const solfile::SectionRef* lk = resume->find("locks")) {
      std::string doc;
      resume_step([&] { doc = solfile::read_section(*resume, *lk); });
      const api::LockResult lr = set_locks(doc, true);
      if (!lr.status.ok()) throw BuildError(api::Code::kFormat, "gs.sol: locks section: " + lr.status.message);
      char buf[160];
      std::snprintf(buf, sizeof buf, "Restored %d node lock(s): %lld locked rows", int(lr.locks), (long long)lr.rows);
      log(buf);
    }
  }
}

uint64_t HuBackend::memory_bytes() const {
  return solver_ ? uint64_t(solver_->memory_bytes()) + (values_ ? values_->memory_bytes() : 0) : 0;
}

api::Capabilities HuBackend::capabilities() const {
  api::Capabilities c;
  c.exact_values = true;
  c.exploitability = true;
  c.node_locking = true;  // E10
  c.resumable = true;
  c.isomorphism = eopt_.isomorphism;
  c.save_modes = (1u << uint32_t(api::SaveMode::kStandard)) | (1u << uint32_t(api::SaveMode::kFull)) |
                 (1u << uint32_t(api::SaveMode::kLean));
  c.limits = {std::string(limit_name(spot_.config.limit))};  // PL4b: the solution's own limit (pl4.md §11.3)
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
  if (!parent_solution_id_.empty()) s += ",\"parent_solution_id\":" + json::quote(parent_solution_id_);
  if (!derived_from_.empty()) s += ",\"derived_from\":" + derived_from_;
  return s + "}";
}

std::string HuBackend::tree_provenance_json() const {
  return tree_ && tree_->has_provenance() ? solfile::tree_provenance_section(*tree_) : std::string();
}

// Save hook (E7a writer): Standard only; atomic (solfile::save_standard). The provenance records the effective
// backend and the engine options as requested.
api::SaveResult HuBackend::save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) {
  if (!solver_) {
    api::SaveResult r;
    r.status = {api::Code::kInvalidArgument, "nothing to save: no solve", ""};
    return r;
  }
  solfile::SaveExtras extras;
  extras.parent_solution_id = parent_solution_id_;
  extras.derived_from_json = derived_from_;
  if (mode == api::SaveMode::kFull) extras.state = state_arena();
  if (mode != api::SaveMode::kLean) {
    try {
      // Optional summaries and values (gsol_format.md §4.6), from the stopped solve's last value pass.
      extras.optional = solfile::optional_sections(*this, *solver_, values_.get(), solver_->iterations());
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception&) {  // the optional sections never block a save
      extras.optional.clear();
    }
  }
  // Bet-size provenance (E8b; gs.tree_provenance/1): optional section so reopened files keep provenance.
  if (tree_ && tree_->has_provenance()) {
    std::string tp = solfile::tree_provenance_section(*tree_);
    if (!tp.empty()) extras.optional.push_back({"tree_provenance", "json", "", std::move(tp)});
  }
  // Node locks (E10; gsol_format.md §4.6 addition): the gs.locks/1 document in effect, so a continued Full save
  // keeps solving the locked game and a loaded file reports its locks.
  if (!locks_json_.empty()) extras.optional.push_back({"locks", "json", "", locks_json_});
  return solfile::save_solve(file, mode, *solver_, eopt_.isomorphism, spot_.spot_json,
                             spot_.spot_key.empty() ? spot::spot_key(spot_.spot_json).spot_key : spot_.spot_key, ctx, backend_name_, options_json(), extras);
}

const Arena* HuBackend::state_arena() const {
  if (const auto* c = dynamic_cast<const CpuSolver*>(solver_.get())) return &c->arena();
#if GPUSOLVER_HAS_GPU_DEVICE
  // HybridSolver::arena() copies the device's river shards back first (CUDA); Metal works in place.
  if (const auto* h = dynamic_cast<const HybridSolver*>(solver_.get())) return &h->arena();
#endif
  return nullptr;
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
    // Locked solves (E10): best responses keep the locked rows, so this is the locked game's exploitability;
    // per-seat gains (br_i - value_i) cost one average-strategy traversal, so they are reported only when it
    // runs anyway (rake) or when locks make them the useful stop metric (Targets::target_seat).
    br_ = solver_->best_response_values();
    expl_chips_ = 0.5 * (br_[0] + br_[1]);
    have_gain_ = false;
    if (solver_->tree().config().raked() || solver_->locked_rows() > 0) {
      const auto cur = solver_->current_values();
      if (solver_->tree().config().raked()) expl_chips_ = 0.5 * ((br_[0] - cur[0]) + (br_[1] - cur[1]));
      gain_ = {br_[0] - cur[0], br_[1] - cur[1]};
      have_gain_ = true;
    }
    measured_it_ = it;
  }
  const double pot = double(spot_.config.starting_pot);
  const double chips = expl_chips_;
  api::MetricVec m = {{"exploitability_pct", 100.0 * chips / pot, it},
                      {"exploitability_chips", chips, it},
                      {"mes_seat0", br_[0] + 0.5 * pot, it},
                      {"mes_seat1", br_[1] + 0.5 * pot, it}};
  if (have_gain_) {
    m.push_back({"gain_pct_seat0", 100.0 * gain_[0] / pot, it});
    m.push_back({"gain_pct_seat1", 100.0 * gain_[1] / pot, it});
  }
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
