// MC11c step 2: the full-width trainer behind converge::ConvergeTrainer (converge_fw.hpp).
#include "mccfr_engine/converge_fw.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

#include "mccfr_engine/hu_flops_eval.hpp"

namespace gs::mccfr::nlhe::converge {

namespace {

class FwTrainer final : public ConvergeTrainer {
 public:
  FwTrainer(const rules::PreflopTree& tree, GameSettings settings, pushfold::ClassTables tables, FwOptions o,
            int64_t per_step, const PreflopGame* game)
      : t_(tree, std::move(settings), std::move(tables), std::move(o)),
        per_step_(std::max<int64_t>(per_step, 1)),
        game_(game) {
    if (t_.has_postflop() && !game_) throw std::invalid_argument("make_fw_trainer: a postflop game needs `game`");
  }
  std::string name() const override { return "fw"; }
  void step() override { t_.iterate(per_step_); }
  uint64_t iterations() const override { return uint64_t(t_.iterations()); }
  std::vector<double> preflop_profile() const override { return t_.average_profile(); }
  const PostflopPolicy* postflop() override {
    if (!t_.has_postflop()) return nullptr;
    snap_ = TablePolicy(*game_, t_.average_postflop());
    return &snap_;
  }
  double proxy_mbb() const override { return std::numeric_limits<double>::quiet_NaN(); }

 private:
  FullWidthTrainer t_;
  int64_t per_step_;
  const PreflopGame* game_;
  TablePolicy snap_;
};

}  // namespace

std::unique_ptr<ConvergeTrainer> make_fw_trainer(const rules::PreflopTree& tree, GameSettings settings,
                                                 pushfold::ClassTables tables, FwOptions options, int64_t per_step,
                                                 const PreflopGame* game) {
  return std::make_unique<FwTrainer>(tree, std::move(settings), std::move(tables), std::move(options), per_step, game);
}

}  // namespace gs::mccfr::nlhe::converge
