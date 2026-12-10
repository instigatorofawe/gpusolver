// nlhe_mccfr and pushfold_exact behind gs::api (MC6): see preflop_backend.hpp. The class: preflop_backend_impl.hpp.
#include "mccfr_engine/preflop_backend_impl.hpp"

namespace gs::mccfr_engine {

namespace preflop_impl {

uint32_t save_bit(SaveMode m) { return 1u << uint32_t(m); }

ThreadQos qos_for(api::Performance p) {
  switch (p) {
    case api::Performance::kBackground: return ThreadQos::kUtility;
    case api::Performance::kMax: return ThreadQos::kUserInteractive;
    default: return ThreadQos::kUserInitiated;
  }
}

namespace {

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

}  // namespace

Spot load_spot(const std::string& text) {
  const spot::CheckResult r = spot::check_preflop(text);
  if (const api::Diagnostic* e = r.first_error()) {
    if (r.legacy) throw BuildError(Code::kFormat, spot::kLegacySpotMessage);
    // MC14: a standalone three-way postflop spot is nlhe_mccfr's (flop_backend.cpp; make_mccfr_backend routes it
    // there before this backend sees it): here only pushfold_exact gets it.
    if (spot::CheckResult m = spot::check(text); m.multiway && !m.preflop_rooted && spot::check_multiway(text).ok())
      throw BuildError(Code::kUnsupported, "three-way postflop spots are solved by nlhe_mccfr (abstracted)");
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
  // UA5: cap tiers too (the game settles with RakeRule::cap_for: players dealt in, or who saw the flop).
  s.settings.rake = spot::rake_rule(n["game"]["rake"].dump());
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
// The backend

void PreflopBackend::build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) {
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

Capabilities PreflopBackend::capabilities() const {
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

std::string PreflopBackend::provenance_json() const {
  if (kind_ == Kind::kLoaded) return loaded_provenance_;
  json p = base_provenance();
  p["iterations"] = iteration();
  return p.dump();
}

void PreflopBackend::set_performance(api::Performance perf, int32_t threads) {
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

int32_t PreflopBackend::threads() const {
  if (engine_) return engine_->threads();
  if (pool_) return pool_->num_threads();
  return 0;
}

void PreflopBackend::iterate(uint32_t n) {
  if (engine_) engine_->run_rounds(n);
  else if (pf_) pf_->step(int64_t(n));
  else throw std::logic_error("a loaded solution does not iterate");
}

uint32_t PreflopBackend::iteration() const {
  if (engine_) return uint32_t(engine_->rounds());
  if (pf_) return uint32_t(pf_->iterations());
  return loaded_iteration_;
}

MetricVec PreflopBackend::measure() {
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

void PreflopBackend::value_pass() {
  if (!no_values_.empty()) return;  // a loaded file without what its values need (load())
  values_iteration_ = iteration();
  if (values_iteration_ == 0) values_iteration_ = 1;  // a loaded file or a fresh build still has values
  value_cache_.clear();
}

nlhe::GameSettings PreflopBackend::game_settings() const {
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

void PreflopBackend::setup_blueprint(const LogFn& log, const std::string& resume_path) {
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

void PreflopBackend::init_post_nav() {
  street_base_.clear();
  for (int t = 0; t < bp_->num_templates(); ++t) {
    const spot::MultiwayTree& at = bp_->mw_template(t);
    std::vector<std::array<int32_t, spot::kMwMaxPlayers>> base(at.size());
    for (uint32_t i = 0; i < at.size(); ++i) {
      const spot::MwNode& n = at.node(i);
      if (n.parent < 0 || at.node(uint32_t(n.parent)).kind == gs::NodeKind::kChance) base[i] = n.commit;
      else base[i] = base[size_t(n.parent)];
    }
    street_base_.push_back(std::move(base));
  }
}

uint64_t PreflopBackend::tables_bytes() const {
  if (!tables_) return 0;
  const auto& t = *tables_;
  return 8 * uint64_t(t.w2.size() + t.eq2.size() + t.w3.size() + t.s3.size() + t.d3.size());
}

json PreflopBackend::base_provenance() const {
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

const std::vector<double>& PreflopBackend::profile() {
  if (kind_ == Kind::kLoaded) return loaded_profile_;
  const uint64_t key = engine_ ? engine_->iteration() : uint64_t(pf_->iterations());
  if (!profile_valid_ || key != profile_key_) {
    profile_ = engine_ ? engine_->average_profile() : pf_->average();
    profile_key_ = key;
    profile_valid_ = true;
  }
  return profile_;
}

}  // namespace preflop_impl

using namespace preflop_impl;

api::EngineInfo nlhe_mccfr_info() {
  api::EngineInfo e;  // the contract's EngineInfo (mccfr.md §7; the stub's), now real
  e.id = kNlheMccfrId;
  e.name = "NLHE MCCFR (2-10 seats)";
  e.version = "0.6.0";
  e.caps.exact_values = false;
  e.caps.exploitability = false;
  // MC18: the lock calls (check_locks / apply_locks / clear_locks / get_locks) work on live jobs at preflop
  // decisions (hand classes; not blueprint postflop nodes: NodeFlags::locks says where). Opened files and
  // pushfold_exact report false (capabilities() below).
  e.caps.node_locking = true;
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
  // MC14: standalone three-way postflop spots (flop_backend.hpp): the mean best-response gain of the three seats on a
  // sample of deals (an estimate; their primary metric), with gain_pct_seat<s> per seat.
  e.metrics.push_back({"exploitability_pct", "Exploitability (three-way spots, sampled)", "% pot", true});
  e.metrics.push_back({"exploitability_chips", "Exploitability (three-way spots, sampled)", "chips", true});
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

namespace {
// nlhe_mccfr's job backend: the preflop backend, or (MC14) the standalone three-way postflop backend when the
// build's spot is a postflop spot of three seats (flop_backend.hpp). Everything else forwards.
class MccfrBackend final : public session::SolveBackend {
 public:
  MccfrBackend() : b_(std::make_unique<PreflopBackend>(Kind::kMccfr)) {}
  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    if (is_three_way_postflop_spot(req.spot_json)) b_ = make_flop3_backend();
    b_->build(req, set_phase, log);
  }
  std::string backend_name() const override { return b_->backend_name(); }
  uint64_t memory_bytes() const override { return b_->memory_bytes(); }
  Capabilities capabilities() const override { return b_->capabilities(); }
  std::string spot_json() const override { return b_->spot_json(); }
  std::string provenance_json() const override { return b_->provenance_json(); }
  std::string tree_provenance_json() const override { return b_->tree_provenance_json(); }
  void set_performance(api::Performance perf, int32_t threads) override { b_->set_performance(perf, threads); }
  int32_t threads() const override { return b_->threads(); }
  bool needs_warmup() const override { return b_->needs_warmup(); }
  void iterate(uint32_t n) override { b_->iterate(n); }
  uint32_t iteration() const override { return b_->iteration(); }
  MetricVec measure() override { return b_->measure(); }
  std::string primary_metric() const override { return b_->primary_metric(); }
  void value_pass() override { b_->value_pass(); }
  uint32_t values_iteration() const override { return b_->values_iteration(); }
  PathResolution resolve(const std::string& path) override { return b_->resolve(path); }
  NavResult navigate(const NodeQuery& q) override { return b_->navigate(q); }
  LineResult line(const std::string& path) override { return b_->line(path); }
  NodeView node(const NodeQuery& q) override { return b_->node(q); }
  ChanceView chance(const std::string& path) override { return b_->chance(path); }
  std::string canonical_path(const std::string& any_form, Status& out) override {
    return b_->canonical_path(any_form, out);
  }
  SaveResult save(const std::string& file, SaveMode mode, const SaveContext& ctx) override {
    return b_->save(file, mode, ctx);
  }
  std::string checkpoint_file() const override { return b_->checkpoint_file(); }
  double checkpoint_every_s() const override { return b_->checkpoint_every_s(); }
  SaveResult checkpoint(const std::string& file) override { return b_->checkpoint(file); }
  api::LockResult set_locks(const std::string& doc, bool apply) override { return b_->set_locks(doc, apply); }
  std::string locks_json() const override { return b_->locks_json(); }
  api::Projection project(const api::ProjectQuery& q) override { return b_->project(q); }  // MC11
  std::shared_ptr<const session::AbstractRootPolicy> abstract_policy(const std::string& path, Status& out) override {
    return b_->abstract_policy(path, out);
  }
  LbrRunner lbr_runner(const api::LbrQuery& q, Status& out) override { return b_->lbr_runner(q, out); }  // MC12a

 private:
  std::unique_ptr<session::SolveBackend> b_;
};
}  // namespace

std::unique_ptr<session::SolveBackend> make_mccfr_backend() { return std::make_unique<MccfrBackend>(); }
std::unique_ptr<session::SolveBackend> make_pushfold_backend() {
  return std::make_unique<PreflopBackend>(Kind::kPushfold);
}

bool set_open_value_options(const std::string& json_text) { return detail::set_open_values(json_text); }

}  // namespace gs::mccfr_engine
