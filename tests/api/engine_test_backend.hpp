// Test-only HU engine backend for JobCore (E3 / E7a tests): a CpuSolver behind session::SolveBackend, wired the
// way E1's live backend delegates its query and save slices: queries to nav::Navigator (E3), the save hook to
// solfile::save_solve (E7a), values from nav::RootValueSource until E2's value pass exists. Not the E1 backend
// (no hybrid, no fallback, no QoS changes); it only makes the worker path testable on this branch.
#pragma once

#include <memory>
#include <string>

#include "gpusolver/solver_cpu.hpp"
#include "gsol/hu_solution.hpp"
#include "gsol/hu_spot.hpp"
#include "nav/navigator.hpp"
#include "session/solve_backend.hpp"

namespace gs::test {

// A small turn spot whose root board QsJs2s8h makes clubs and diamonds interchangeable (suit isomorphism on the
// river), with enough hands that strategy/river is zstd-compressed.
inline constexpr const char* kTurnSpotJson =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"ante":0,"rake":{"pct":0},"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":300},{"id":"BTN","role":"IP","stack":300}],)"
    R"("start":{"street":"turn","board":"QsJs2s8h","pot":100,"in_hand":["BB","BTN"],"to_act":"BB"},)"
    R"("ranges":{"BB":"AA,KK,QQ,JJ,TT,99,88,77,AKs,AQs,AJs,ATs,KQs,KJs,QJs,JTs,T9s,98s,87s,AKo,AQo,KQo",)"
    R"("BTN":"AA,KK,QQ,JJ,TT,99,AKs,AQs,AJs,KQs,KJs,QJs,JTs,T9s,AKo,AQo,KJo"},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"turn":[{"seat":"BB","bet":"50","raise":""},)"
    R"({"seat":"BTN","bet":"50","raise":"3x"}],"river":[{"seat":"BB","bet":"75","raise":"3x"},)"
    R"({"seat":"BTN","bet":"75","raise":"3x"}]}}})";

class EngineTestBackend final : public session::SolveBackend {
 public:
  void build(const session::BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    set_phase("tree");
    spot_ = std::make_unique<solfile::HuSpot>(solfile::hu_spot_compiler()(req.spot_json));
    tree_ = std::make_unique<ActionTree>(spot_->config);
    iso_ = req.options.engine_json.find("\"isomorphism\":false") == std::string::npos;
    options_ = req.options.engine_json.empty() ? "{}" : req.options.engine_json;
    set_phase("allocating");
    const CardMask bm = mask_of(spot_->board);
    CpuSolverOptions o;
    o.use_isomorphism = iso_;
    o.num_threads = 4;
    o.qos = ThreadQos::kUtility;
    solver_ = std::make_unique<CpuSolver>(
        *tree_, spot_->board,
        std::array<PrivateHands, 2>{private_hands(spot_->ranges[0], bm), private_hands(spot_->ranges[1], bm)}, o);
    values_ = std::make_unique<nav::RootValueSource>(*solver_);
    nav_ = std::make_unique<nav::Navigator>(*solver_, spot_->board, iso_, spot_->meta);
    nav_->set_value_source(values_.get());
    log("Build tree OK!");
  }
  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return solver_ ? solver_->memory_bytes() : 0; }
  api::Capabilities capabilities() const override {
    api::Capabilities c;
    c.save_modes = 1u << uint32_t(api::SaveMode::kStandard);
    c.isomorphism = iso_;
    return c;
  }
  std::string spot_json() const override { return spot_ ? spot_->canonical_json : std::string(); }
  std::string provenance_json() const override { return R"({"backend":"cpu","engine":"hu_postflop"})"; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return solver_ ? solver_->num_threads() : 0; }
  void iterate(uint32_t n) override { solver_->iterate(int(n)); }
  uint32_t iteration() const override { return solver_->iterations(); }
  api::MetricVec measure() override {
    const auto br = solver_->best_response_values();
    const double pot = spot_->config.starting_pot, ex = 0.5 * (br[0] + br[1]);
    const uint32_t it = solver_->iterations();
    return {{"exploitability_pct", 100 * ex / pot, it}, {"exploitability_chips", ex, it},
            {"mes_seat0", br[0] + pot / 2, it}, {"mes_seat1", br[1] + pot / 2, it}};
  }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override { values_->refresh(); }
  uint32_t values_iteration() const override { return values_->values_iteration(); }
  session::PathResolution resolve(const std::string& path) override {
    const auto r = nav_->resolve(path);
    return {r.status, r.display_path, r.resolved_path, r.suit_perm};
  }
  api::NavResult navigate(const api::NodeQuery& q) override { return nav_->navigate(q, solver_->iterations()); }
  api::LineResult line(const std::string& path) override { return nav_->line(path); }
  api::NodeView node(const api::NodeQuery& q) override { return nav_->node(q, solver_->iterations()); }
  api::ChanceView chance(const std::string& path) override { return nav_->chance(path); }
  std::string canonical_path(const std::string& any, api::Status& out) override { return nav_->canonical_path(any, out); }
  api::SaveResult save(const std::string& file, api::SaveMode mode, const session::SaveContext& ctx) override {
    return solfile::save_solve(file, mode, *solver_, iso_, spot_->canonical_json, "", ctx, backend_name(), options_);
  }

  Solver& solver() { return *solver_; }

 private:
  std::unique_ptr<solfile::HuSpot> spot_;
  std::unique_ptr<ActionTree> tree_;
  std::unique_ptr<Solver> solver_;
  std::unique_ptr<nav::RootValueSource> values_;
  std::unique_ptr<nav::Navigator> nav_;
  bool iso_ = true;
  std::string options_;
};

// A directly constructed solve of a spot (no JobCore).
struct DirectSolve {
  solfile::HuSpot spot;
  std::unique_ptr<ActionTree> tree;
  std::unique_ptr<CpuSolver> solver;
  DirectSolve(const std::string& spot_json, bool iso, int iterations, int threads = 4)
      : spot(solfile::compile_hu_spot(spot_json)), tree(std::make_unique<ActionTree>(spot.config)) {
    const CardMask bm = mask_of(spot.board);
    CpuSolverOptions o;
    o.use_isomorphism = iso;
    o.num_threads = threads;
    o.qos = ThreadQos::kUtility;
    solver = std::make_unique<CpuSolver>(
        *tree, spot.board,
        std::array<PrivateHands, 2>{private_hands(spot.ranges[0], bm), private_hands(spot.ranges[1], bm)}, o);
    if (iterations > 0) solver->iterate(iterations);
  }
};

}  // namespace gs::test
