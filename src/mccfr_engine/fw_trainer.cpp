// MC11c step 2: the full-width blueprint trainer's facade (fw_trainer.hpp).
#include "mccfr_engine/fw_trainer.hpp"

#include <stdexcept>

namespace gs::mccfr::nlhe {

FullWidthTrainer::FullWidthTrainer(const rules::PreflopTree& tree, GameSettings settings, pushfold::ClassTables tables,
                                   FwOptions options)
    : settings_(std::move(settings)), tables_(std::move(tables)) {
  if (tree.seats() != 2) throw std::invalid_argument("full-width trainer: heads-up trees only");
  cg_ = std::make_unique<pushfold::ClassGame>(tree, tables_, TerminalModel::kTrueGame);
  if (settings_.blueprint && !settings_.blueprint->empty())
    post_ = std::make_unique<TiedRootValues>(*cg_, settings_, std::move(options.postflop));
  pre_ = std::make_unique<FwPreflopCfr>(*cg_, options.preflop, post_.get());
}
FullWidthTrainer::~FullWidthTrainer() = default;

void FullWidthTrainer::iterate(int64_t n) { pre_->iterate(n); }
int64_t FullWidthTrainer::iterations() const { return pre_->iterations(); }
std::vector<double> FullWidthTrainer::average_profile() const { return pre_->average(); }
const std::vector<double>& FullWidthTrainer::current_profile() const { return pre_->current(); }
bool FullWidthTrainer::has_postflop() const { return post_ != nullptr; }
std::vector<float> FullWidthTrainer::average_postflop() const {
  return post_ ? post_->average_postflop() : std::vector<float>{};
}
std::vector<float> FullWidthTrainer::current_postflop() const {
  return post_ ? post_->current_postflop() : std::vector<float>{};
}
std::array<double, 2> FullWidthTrainer::current_values() { return pre_->current_values(); }
const pushfold::ClassGame& FullWidthTrainer::class_game() const { return *cg_; }
const TiedRootValues* FullWidthTrainer::postflop() const { return post_.get(); }
double FullWidthTrainer::preflop_seconds() const { return pre_->preflop_seconds(); }
uint64_t FullWidthTrainer::memory_bytes() const {
  return (post_ ? post_->memory_bytes() : 0) + uint64_t(3 * cg_->profile_size() * sizeof(double));
}

}  // namespace gs::mccfr::nlhe
