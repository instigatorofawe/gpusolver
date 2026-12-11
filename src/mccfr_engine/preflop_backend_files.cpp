// The preflop backend's saves, checkpoints and opened files (gs.sol/2, gs.pfref/1; preflop_backend_impl.hpp).
#include "mccfr_engine/preflop_backend_impl.hpp"

namespace gs::mccfr_engine {

namespace preflop_impl {

// ---- Saves, checkpoints, opened files
SaveResult PreflopBackend::checkpoint(const std::string& file) {
  SaveContext ctx;
  ctx.solution_id = session::make_uuid_v7();
  ctx.progress.iteration = iteration();
  ctx.progress.metrics = last_metrics_;
  return save(file, SaveMode::kFull, ctx);
}

SaveResult PreflopBackend::save(const std::string& file, SaveMode mode, const SaveContext& ctx) {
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

void PreflopBackend::load(const std::string& path, const std::string& abstraction_file) {
  loaded_file_ = std::make_unique<PreflopFile>(read_preflop_header(path));
  const PreflopFile& f = *loaded_file_;
  if (f.classes != uint32_t(K))  // PL8 second slice: Omaha files open on the variant backend (open_variant_solution)
    throw solfile::FormatError("gs.sol: " + f.game + " is an Omaha preflop solution");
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

void PreflopBackend::load_pfref(const std::string& path) {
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

std::string PreflopBackend::summary_preflop(const std::vector<double>& prof) {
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

}  // namespace preflop_impl

using namespace preflop_impl;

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

}  // namespace gs::mccfr_engine
