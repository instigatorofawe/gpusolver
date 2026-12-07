#include "gsol/hu_solution.hpp"

#include <stdexcept>

#include "gpusolver/chance.hpp"
#include "gpusolver/node_values.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/tree_layout.hpp"
#include "gsol/node_fill.hpp"
#include "gsol/summaries.hpp"

namespace gs::solfile {

namespace {

std::array<PrivateHands, 2> spot_hands(const HuSpot& sp) {
  const CardMask bm = mask_of(sp.board);
  return {private_hands(sp.ranges[0], bm), private_hands(sp.ranges[1], bm)};
}

std::string header_string(const FileInfo& fi, const char* key) {
  const json::Value* v = fi.header.find(key);
  return v && v->is_string() ? v->as_string() : std::string();
}

// The CpuSolver layout (solver_cpu.cpp CpuEngine::layout_options): one chunk, no river scratch, lanes 1.
LayoutOptions cpu_layout_options(bool iso, bool browse_only) {
  LayoutOptions lo;
  lo.use_isomorphism = iso;
  lo.terminal_lanes = 1;
  lo.river_scratch = false;
  lo.alias_regrets = browse_only;
  return lo;
}

class LoadedSolution final : public session::SolveBackend {
 public:
  LoadedSolution(FileInfo fi, HuSpot spot, const OpenOptions& o) : fi_(std::move(fi)), spot_(std::move(spot)) {
    // Header facts.
    const json::Value& layout = fi_.header["layout"];
    iso_ = layout["isomorphism"].as_bool("layout.isomorphism");
    if (const json::Value* q = layout.find("quant"); q && q->is_string() && q->as_string() != "u16" && q->as_string() != "u8")
      throw FormatError("gs.sol: unknown layout.quant " + q->as_string());
    save_mode_ = header_string(fi_, "save_mode");
    if (save_mode_.empty()) save_mode_ = "standard";
    // Standard and Full files open through their strategy sections; No rivers / No turns are v0.3 (E12).
    if (save_mode_ != "standard" && save_mode_ != "full")
      throw std::domain_error("gs.sol: save mode " + save_mode_ + " cannot be opened by this version");
    spot_key_ = header_string(fi_, "spot_key");
    solution_id_ = header_string(fi_, "solution_id");
    if (const json::Value* p = fi_.header.find("provenance"); p && p->is_object()) provenance_ = json::canonical(*p);
    else provenance_ = "{}";

    // Tree and hands: E8 switches the load path to the stored `tree` section (verified against its header
    // fingerprint) rather than rebuilding from the spot's default size rules.
    tree_ = std::make_unique<ActionTree>(load_stored_tree(fi_, spot_.config));
    auto ph = spot_hands(spot_);
    verify_hands(fi_, ph);

    // Solver (cpu backend; the full arena, gui.md §3.7, or without the regret region when browsing only).
    CpuSolverOptions so;
    so.use_isomorphism = iso_;
    so.num_threads = o.threads;
    so.qos = o.qos;
    so.browse_only = o.browse_only;
    auto cpu = std::make_unique<CpuSolver>(*tree_, spot_.board, std::move(ph), so);
    verify_boards(fi_, *tree_, cpu->layout());

    // Strategies, then one value pass (E2's per-node values, as a stopped solve has them).
    load_strategies(fi_, *cpu);
    summary_root_ = read_section(fi_, *fi_.find("summary/root"));
    const json::Value summary = json::parse(summary_root_);
    iteration_ = uint32_t(summary["iteration"].as_int("summary/root.iteration"));
    for (const auto& [k, v] : summary.as_object()) {
      if (k == "ev" || k == "mes") {
        const auto& a = v.as_array(k);
        for (size_t s = 0; s < a.size() && s < 2; ++s)
          metrics_.push_back({(k == "ev" ? "ev_seat" : "mes_seat") + std::to_string(s), a[s].as_number(k), iteration_});
      } else if (k == "exploitability_chips" || k == "exploitability_pct") {
        metrics_.push_back({k, v.as_number(k), iteration_});
      }
    }
    // The values carry the solve's iteration (at least 1: 0 means "no pass yet", nodeview.md §6).
    cpu->set_iterations(std::max<uint32_t>(1, iteration_));
    solver_ = std::move(cpu);
    values_ = std::make_unique<ValueEvaluator>(*solver_);
    values_->value_pass();
    source_ = std::make_unique<EvaluatorValueSource>(*solver_, *values_, nullptr);
    nav_ = std::make_unique<nav::Navigator>(*solver_, spot_.board, iso_, spot_.meta);
    nav_->set_value_source(source_.get());
  }

  // ---- Build / solve: a loaded solution is browse-only (a Full file continues through Job::build_from_file).
  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override {
    throw std::logic_error("a loaded solution cannot be rebuilt");
  }
  std::string backend_name() const override { return "cpu (loaded)"; }
  uint64_t memory_bytes() const override { return solver_->memory_bytes() + values_->memory_bytes(); }
  api::Capabilities capabilities() const override {
    api::Capabilities c;
    c.resumable = save_mode_ == "full";  // its file continues through Job::build_from_file
    c.isomorphism = iso_;
    c.save_modes = 1u << uint32_t(api::SaveMode::kStandard);
    return c;
  }
  std::string spot_json() const override { return spot_.canonical_json; }
  std::string provenance_json() const override { return provenance_; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return solver_->num_threads(); }
  void iterate(uint32_t) override { throw std::logic_error("a loaded solution cannot continue solving"); }
  uint32_t iteration() const override { return iteration_; }
  api::MetricVec measure() override { return metrics_; }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override { values_->value_pass(); }
  uint32_t values_iteration() const override { return values_->has_values() ? values_->values_iteration() : 0; }

  // ---- Queries (E3 / E8)
  api::TreeOutline outline(const std::string& from_path, int32_t depth) const { return nav_->outline(from_path, depth); }
  session::PathResolution resolve(const std::string& path) override {
    const auto r = nav_->resolve(path);
    return {r.status, r.display_path, r.resolved_path, r.suit_perm};
  }
  api::NavResult navigate(const api::NodeQuery& q) override { return nav_->navigate(q, iteration_); }
  api::LineResult line(const std::string& path) override { return nav_->line(path); }
  api::NodeView node(const api::NodeQuery& q) override { return nav_->node(q, iteration_); }
  api::ChanceView chance(const std::string& path) override { return nav_->chance(path); }
  std::string canonical_path(const std::string& any, api::Status& out) override { return nav_->canonical_path(any, out); }

  // ---- Save: a loaded solution can be written again as Standard, keeping its spot key, provenance and
  // summary/root, and gaining the optional sections of v0.2 (E7b) recomputed from the loaded strategies. A new
  // solution_id (ctx) records the loaded one as provenance.parent_solution_id. Internal (SolveBackend::save):
  // the facade has no Solution::save entry point (gui.md N-8).
  api::SaveResult save(const std::string& file, api::SaveMode mode, const session::SaveContext& ctx) override {
    api::SaveResult r;
    if (mode != api::SaveMode::kStandard) {
      r.status = {api::Code::kUnsupported, "a loaded solution saves as Standard only (no solver state)", ""};
      return r;
    }
    try {
      StandardInput in;
      in.solver = solver_.get();
      in.isomorphism = iso_;
      in.spot_json = spot_.canonical_json;
      in.spot_key = spot_key_;
      in.solution_id = ctx.solution_id.empty() ? solution_id_ : ctx.solution_id;
      in.provenance_json =
          in.solution_id != solution_id_ && !solution_id_.empty() ? with_parent(provenance_, solution_id_) : provenance_;
      in.summary_root_json = summary_root_;  // keep the solve's iteration and metrics (consistent with provenance)
      in.optional = optional_sections(*this, *solver_, values_.get(), iteration_);
      return save_standard(file, in);
    } catch (const std::bad_alloc&) {
      r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
    } catch (const std::exception& e) {
      r.status = {api::Code::kInternal, e.what(), ""};
    }
    return r;
  }

 private:
  FileInfo fi_;
  HuSpot spot_;
  bool iso_ = false;
  std::string save_mode_, spot_key_, solution_id_, provenance_, summary_root_;
  uint32_t iteration_ = 0;
  api::MetricVec metrics_;
  std::unique_ptr<ActionTree> tree_;
  std::unique_ptr<Solver> solver_;
  std::unique_ptr<ValueEvaluator> values_;
  std::unique_ptr<EvaluatorValueSource> source_;  // before nav_: destroyed after it
  std::unique_ptr<nav::Navigator> nav_;
};

}  // namespace

HuSpot compile_stored_spot(const FileInfo& fi) {
  const json::Value* spot = fi.header.find("spot");
  if (!spot || !spot->is_object()) throw FormatError("gs.sol: header has no spot");
  try {
    return hu_spot_compiler()(json::canonical(*spot));
  } catch (const json::ParseError& e) {
    throw FormatError(std::string("gs.sol: stored spot: ") + e.what());
  }
}

ActionTree load_stored_tree(const FileInfo& fi, const TreeConfig& config) {
  const SectionRef* ts = fi.find("tree");
  if (!ts) throw FormatError("gs.sol: missing required section tree");
  const std::string stored_tree = read_section(fi, *ts);
  const std::string fp = fi.header["tree"]["fingerprint"].as_string("tree.fingerprint");
  if (fp != fingerprint(stored_tree)) throw FormatError("gs.sol: tree section does not match its fingerprint");
  const std::vector<TreeRecord> recs = parse_tree(stored_tree);
  if (const json::Value* nc = fi.header["tree"].find("nodes");
      nc && nc->is_number() && nc->as_int("tree.nodes") != int64_t(recs.size()))
    throw FormatError("gs.sol: tree section node count does not match header tree.nodes");
  std::vector<StoredTreeNode> nodes;
  nodes.reserve(recs.size());
  for (size_t i = 0; i < recs.size(); ++i) {
    const TreeRecord& r = recs[i];
    if (r.kind > 3 || r.street < 1 || r.street > 3 || r.action > 7 || (r.flags & ~1u) != 0)
      throw FormatError("gs.sol: bad tree record " + std::to_string(i));
    StoredTreeNode s;
    s.parent = r.parent == 0xFFFFFFFFu ? -1 : int32_t(r.parent);
    s.kind = NodeKind(r.kind);
    s.street = Street(r.street - 1);
    if (s.kind == NodeKind::kDecision || s.kind == NodeKind::kFold) {
      if (r.actor > 1) throw FormatError("gs.sol: bad tree record actor " + std::to_string(i));
      s.player = r.actor;
    } else {
      if (r.actor != 0xFF) throw FormatError("gs.sol: bad tree record actor " + std::to_string(i));
      s.player = 0;
    }
    s.action = {ActionKind(r.action), r.amount};
    s.num_children = r.children;
    s.runout = (r.flags & 1u) != 0;
    s.child_index = r.child_index;
    s.commit = {r.commit0, r.commit1};
    s.pot = r.pot;
    nodes.push_back(s);
  }
  try {
    ActionTree tree = ActionTree::from_stored(config, nodes);
    if (tree_section(tree) != stored_tree) throw FormatError("gs.sol: tree section does not round-trip cleanly");
    return tree;
  } catch (const FormatError&) {
    throw;
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: invalid stored tree: ") + e.what());
  }
}

void verify_hands(const FileInfo& fi, const std::array<PrivateHands, 2>& ph) {
  const HandsData hd = parse_hands(read_section(fi, *fi.find("hands")));
  for (int p = 0; p < 2; ++p) {
    bool same = hd.combos[p].size() == ph[p].hands.size();
    for (size_t i = 0; same && i < ph[p].hands.size(); ++i)
      same = hd.combos[p][i] == combo_index(ph[p].hands[i]) && hd.weights[p][i] == ph[p].weights[i];
    if (!same) throw FormatError("gs.sol: hands section does not match the stored spot's ranges");
  }
}

void verify_tree_and_hands(const FileInfo& fi, const ActionTree& tree, const std::array<PrivateHands, 2>& ph) {
  const std::string stored_tree = read_section(fi, *fi.find("tree"));
  parse_tree(stored_tree);  // structural checks
  const std::string fp = fi.header["tree"]["fingerprint"].as_string("tree.fingerprint");
  if (fp != fingerprint(stored_tree)) throw FormatError("gs.sol: tree section does not match its fingerprint");
  if (tree_section(tree) != stored_tree)
    throw FormatError("gs.sol: tree fingerprint mismatch: the stored spot builds a different tree (" + fp + ")");
  verify_hands(fi, ph);
}

void verify_boards(const FileInfo& fi, const ActionTree& tree, const TreeLayout& layout) {
  if (!has_boards_section(tree)) return;
  const SectionRef* bs = fi.find("boards");
  if (!bs) throw FormatError("gs.sol: missing required section boards");
  const std::string stored = read_section(fi, *bs);
  if (const json::Value* bf = fi.header["layout"].find("boards_fingerprint");
      bf && bf->is_string() && bf->as_string() != fingerprint(stored))
    throw FormatError("gs.sol: boards section does not match its fingerprint");
  if (boards_section(layout) != stored)
    throw FormatError("gs.sol: board instances differ from the rebuilt layout (isomorphism or engine change)");
}

std::unique_ptr<session::SolveBackend> open_solution(const std::string& path, api::Status& out, const OpenOptions& o) {
  out = {};
  try {
    FileInfo fi = read_info(path);
    HuSpot spot = compile_stored_spot(fi);
    return std::make_unique<LoadedSolution>(std::move(fi), std::move(spot), o);
  } catch (const FormatError& e) {
    out = {api::Code::kFormat, e.what(), ""};
  } catch (const std::bad_alloc&) {
    out = {api::Code::kOutOfMemory, "out of memory opening " + path, ""};
  } catch (const std::domain_error& e) {
    out = {api::Code::kUnsupported, e.what(), ""};
  } catch (const std::invalid_argument& e) {  // spot compile / tree config / header field types
    out = {api::Code::kFormat, std::string("gs.sol: ") + e.what(), ""};
  } catch (const std::exception& e) {  // read_info's I/O errors
    out = {api::Code::kIo, e.what(), ""};
  } catch (...) {
    out = {api::Code::kInternal, "solution_open failed", ""};
  }
  return nullptr;
}

std::optional<api::TreeOutline> loaded_outline(const session::SolveBackend& b, const std::string& from_path,
                                               int32_t depth) {
  if (const auto* ls = dynamic_cast<const LoadedSolution*>(&b)) return ls->outline(from_path, depth);
  return std::nullopt;
}

uint64_t estimate_open_bytes(const FileInfo& fi, bool browse_only) {
  const HuSpot spot = compile_stored_spot(fi);
  const ActionTree tree = load_stored_tree(fi, spot.config);
  const auto ph = spot_hands(spot);
  const bool iso = fi.header["layout"]["isomorphism"].as_bool("layout.isomorphism");
  const TreeLayout layout(tree, spot.board, {ph[0].hands, ph[1].hands}, cpu_layout_options(iso, browse_only),
                          isomorphic_outcomes, {ph[0].weights, ph[1].weights});
  // The value rows of the evaluator (ValueEvaluator::reserve: EV and weight per flop / turn instance and hand).
  uint64_t upper = 0;
  for (const TreeNode& n : tree.nodes())
    if (n.street != Street::kRiver) upper += uint64_t(layout.num_boards(n.street));
  const uint64_t value_rows = upper * uint64_t(ph[0].size() + ph[1].size()) * 2 * sizeof(float);
  // Arena plus per-thread river workspaces and terminal indexes (an upper bound; checked against
  // CpuSolver::memory_bytes() in tests/api/test_gsol_e7a.cpp).
  return uint64_t(double(layout.arena_bytes()) * 1.1) + value_rows + (uint64_t(8) << 20);
}

std::string with_parent(const std::string& provenance_json, const std::string& parent) {
  json::Value p = json::parse(provenance_json.empty() ? "{}" : provenance_json);
  if (!p.is_object()) p = json::Value::object();
  if (!parent.empty()) p.set("parent_solution_id", json::Value::string(parent));
  return json::canonical(p);
}

api::SaveResult save_solve(const std::string& file, api::SaveMode mode, Solver& solver, bool isomorphism,
                           const std::string& spot_json, const std::string& spot_key,
                           const session::SaveContext& ctx, const std::string& backend,
                           const std::string& options_json, const SaveExtras& extras) {
  api::SaveResult r;
  if (mode != api::SaveMode::kStandard && mode != api::SaveMode::kFull) {
    r.status = {api::Code::kUnsupported, "No rivers / No turns saves are v0.3 (E12)", ""};
    return r;
  }
  if (mode == api::SaveMode::kFull && !extras.state) {
    r.status = {api::Code::kUnsupported, "this solver cannot save its state (Full)", ""};
    return r;
  }
  try {
    StandardInput in;
    in.solver = &solver;
    in.isomorphism = isomorphism;
    in.spot_json = spot_json;
    in.spot_key = spot_key;
    in.solution_id = ctx.solution_id;
    in.provenance_json =
        with_parent(make_provenance(ctx.progress, backend, options_json, solver.iterations()), extras.parent_solution_id);
    in.optional = extras.optional;
    if (mode == api::SaveMode::kFull) {
      in.save_mode = "full";
      in.state_json = state_header_json(solver.iterations());
      for (OptionalSection& s : state_sections(solver, *extras.state)) in.optional.push_back(std::move(s));
    }
    return save_standard(file, in);
  } catch (const std::bad_alloc&) {
    r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
  } catch (const std::exception& e) {
    r.status = {api::Code::kInternal, e.what(), ""};
  }
  return r;
}

}  // namespace gs::solfile
