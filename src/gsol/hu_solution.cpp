#include "gsol/hu_solution.hpp"

#include <stdexcept>

#include "gpusolver/chance.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs::solfile {

namespace {

std::array<PrivateHands, 2> spot_hands(const HuSpot& sp) {
  const CardMask bm = mask_of(sp.board);
  return {private_hands(sp.ranges[0], bm), private_hands(sp.ranges[1], bm)};
}

HuSpot compile_stored_spot(const FileInfo& fi) {
  const json::Value* spot = fi.header.find("spot");
  if (!spot || !spot->is_object()) throw FormatError("gs.sol: header has no spot");
  try {
    return hu_spot_compiler()(json::canonical(*spot));
  } catch (const json::ParseError& e) {
    throw FormatError(std::string("gs.sol: stored spot: ") + e.what());
  }
}

class LoadedSolution final : public session::SolveBackend {
 public:
  LoadedSolution(FileInfo fi, HuSpot spot, const OpenOptions& o) : fi_(std::move(fi)), spot_(std::move(spot)) {
    // Header facts.
    const json::Value& layout = fi_.header["layout"];
    iso_ = layout["isomorphism"].as_bool("layout.isomorphism");
    if (const json::Value* q = layout.find("quant"); q && q->is_string() && q->as_string() != "u16" && q->as_string() != "u8")
      throw FormatError("gs.sol: unknown layout.quant " + q->as_string());
    if (const json::Value* m = fi_.header.find("save_mode"); m && m->is_string() && m->as_string() != "standard")
      throw std::domain_error("gs.sol: save mode " + m->as_string() + " cannot be opened by this version");
    if (const json::Value* k = fi_.header.find("spot_key"); k && k->is_string()) spot_key_ = k->as_string();
    if (const json::Value* id = fi_.header.find("solution_id"); id && id->is_string()) solution_id_ = id->as_string();
    if (const json::Value* p = fi_.header.find("provenance"); p && p->is_object()) provenance_ = json::canonical(*p);
    else provenance_ = "{}";

    // Tree: rebuilt from the spot, verified against the stored section (v0.1 rule; E8 makes the section the
    // source of truth).
    tree_ = std::make_unique<ActionTree>(spot_.config);
    const std::string stored_tree = read_section(fi_, *fi_.find("tree"));
    parse_tree(stored_tree);  // structural checks
    const std::string fp = fi_.header["tree"]["fingerprint"].as_string("tree.fingerprint");
    if (fp != fingerprint(stored_tree)) throw FormatError("gs.sol: tree section does not match its fingerprint");
    if (tree_section(*tree_) != stored_tree)
      throw FormatError("gs.sol: tree fingerprint mismatch: the stored spot builds a different tree (" + fp + ")");

    // Hands: the stored lists must be what the spot's ranges give on the board.
    auto ph = spot_hands(spot_);
    const HandsData hd = parse_hands(read_section(fi_, *fi_.find("hands")));
    for (int p = 0; p < 2; ++p) {
      bool same = hd.combos[p].size() == ph[p].hands.size();
      for (size_t i = 0; same && i < ph[p].hands.size(); ++i)
        same = hd.combos[p][i] == combo_index(ph[p].hands[i]) && hd.weights[p][i] == ph[p].weights[i];
      if (!same) throw FormatError("gs.sol: hands section does not match the stored spot's ranges");
    }

    // Solver (cpu backend; the full arena, gui.md §3.7).
    CpuSolverOptions so;
    so.use_isomorphism = iso_;
    so.num_threads = o.threads;
    so.qos = o.qos;
    solver_ = std::make_unique<CpuSolver>(*tree_, spot_.board, std::move(ph), so);

    // Board instances.
    if (has_boards_section(*tree_)) {
      const SectionRef* bs = fi_.find("boards");
      if (!bs) throw FormatError("gs.sol: missing required section boards");
      const std::string stored = read_section(fi_, *bs);
      if (const json::Value* bf = layout.find("boards_fingerprint"); bf && bf->is_string() && bf->as_string() != fingerprint(stored))
        throw FormatError("gs.sol: boards section does not match its fingerprint");
      if (boards_section(solver_->layout()) != stored)
        throw FormatError("gs.sol: board instances differ from the rebuilt layout (isomorphism or engine change)");
    }

    // Strategies, then one value pass.
    load_strategies(fi_, *solver_);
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
    values_ = std::make_unique<nav::RootValueSource>(*solver_);
    values_->refresh(std::max<uint32_t>(1, iteration_));
    nav_ = std::make_unique<nav::Navigator>(*solver_, spot_.board, iso_, spot_.meta);
    nav_->set_value_source(values_.get());
  }

  // ---- Build / solve: a loaded Standard solution is browse-only.
  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override {
    throw std::logic_error("a loaded solution cannot be rebuilt");
  }
  std::string backend_name() const override { return "cpu (loaded)"; }
  uint64_t memory_bytes() const override { return solver_->memory_bytes(); }
  api::Capabilities capabilities() const override {
    api::Capabilities c;
    c.resumable = false;
    c.isomorphism = iso_;
    c.save_modes = 1u << uint32_t(api::SaveMode::kStandard);
    return c;
  }
  std::string spot_json() const override { return spot_.canonical_json; }
  std::string provenance_json() const override { return provenance_; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return solver_->num_threads(); }
  void iterate(uint32_t) override { throw std::logic_error("a loaded Standard solution cannot continue solving"); }
  uint32_t iteration() const override { return iteration_; }
  api::MetricVec measure() override { return metrics_; }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override { values_->refresh(std::max<uint32_t>(1, iteration_)); }
  uint32_t values_iteration() const override { return values_->values_iteration(); }

  // ---- Queries (E3)
  session::PathResolution resolve(const std::string& path) override {
    const auto r = nav_->resolve(path);
    return {r.status, r.display_path, r.resolved_path, r.suit_perm};
  }
  api::NavResult navigate(const api::NodeQuery& q) override { return nav_->navigate(q, iteration_); }
  api::LineResult line(const std::string& path) override { return nav_->line(path); }
  api::NodeView node(const api::NodeQuery& q) override { return nav_->node(q, iteration_); }
  api::ChanceView chance(const std::string& path) override { return nav_->chance(path); }
  std::string canonical_path(const std::string& any, api::Status& out) override { return nav_->canonical_path(any, out); }

  // ---- Save: a loaded solution can be written again (Standard), keeping its provenance and summary/root.
  // Internal (SolveBackend::save): the v0.1 facade has no Solution::save entry point (gui.md N-8).
  api::SaveResult save(const std::string& file, api::SaveMode mode, const session::SaveContext& ctx) override {
    if (mode != api::SaveMode::kStandard) {
      api::SaveResult r;
      r.status = {api::Code::kUnsupported, "only Standard saves exist in v0.1", ""};
      return r;
    }
    StandardInput in;
    in.solver = solver_.get();
    in.isomorphism = iso_;
    in.spot_json = spot_.canonical_json;
    in.spot_key = spot_key_;
    in.solution_id = ctx.solution_id.empty() ? solution_id_ : ctx.solution_id;
    in.provenance_json = provenance_;
    in.summary_root_json = summary_root_;  // keep the solve's iteration and metrics (consistent with provenance)
    return save_standard(file, in);
  }

 private:
  FileInfo fi_;
  HuSpot spot_;
  bool iso_ = false;
  std::string spot_key_, solution_id_, provenance_, summary_root_;
  uint32_t iteration_ = 0;
  api::MetricVec metrics_;
  std::unique_ptr<ActionTree> tree_;
  std::unique_ptr<Solver> solver_;
  std::unique_ptr<nav::RootValueSource> values_;
  std::unique_ptr<nav::Navigator> nav_;
};

}  // namespace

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

uint64_t estimate_open_bytes(const FileInfo& fi) {
  const HuSpot spot = compile_stored_spot(fi);
  const ActionTree tree(spot.config);
  const auto ph = spot_hands(spot);
  const bool iso = fi.header["layout"]["isomorphism"].as_bool("layout.isomorphism");
  // The CpuSolver layout (solver_cpu.cpp CpuEngine::layout_options): one chunk, no river scratch, lanes 1.
  LayoutOptions lo;
  lo.use_isomorphism = iso;
  lo.terminal_lanes = 1;
  lo.river_scratch = false;
  const TreeLayout layout(tree, spot.board, {ph[0].hands, ph[1].hands}, lo, isomorphic_outcomes,
                          {ph[0].weights, ph[1].weights});
  // Arena plus per-thread river workspaces and terminal indexes (an upper bound; checked against
  // CpuSolver::memory_bytes() in tests/api/test_gsol_e7a.cpp).
  return uint64_t(double(layout.arena_bytes()) * 1.1) + (uint64_t(8) << 20);
}

api::SaveResult save_solve(const std::string& file, api::SaveMode mode, Solver& solver, bool isomorphism,
                           const std::string& spot_json, const std::string& spot_key,
                           const session::SaveContext& ctx, const std::string& backend,
                           const std::string& options_json) {
  api::SaveResult r;
  if (mode != api::SaveMode::kStandard) {
    r.status = {api::Code::kUnsupported, "only Standard saves exist in v0.1", ""};
    return r;
  }
  try {
    StandardInput in;
    in.solver = &solver;
    in.isomorphism = isomorphism;
    in.spot_json = spot_json;
    in.spot_key = spot_key;
    in.solution_id = ctx.solution_id;
    in.provenance_json = make_provenance(ctx.progress, backend, options_json, solver.iterations());
    return save_standard(file, in);
  } catch (const std::exception& e) {
    r.status = {api::Code::kInternal, e.what(), ""};
  }
  return r;
}

}  // namespace gs::solfile
