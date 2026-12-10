// MC11c step 2: the preflop half of the full-width trainer (fw_preflop.hpp). STUB until work unit U1 lands.
#include "mccfr_engine/fw_preflop.hpp"

#include <stdexcept>

namespace gs::mccfr::nlhe {

namespace {
[[noreturn]] void todo() { throw std::logic_error("FwPreflopCfr: not implemented yet (MC11c work unit U1)"); }
}  // namespace

struct FwPreflopCfr::Impl {
  std::vector<double> sigma;
};

FwPreflopCfr::FwPreflopCfr(const pushfold::ClassGame&, FwPreflopOptions, FwRootValues*)
    : impl_(std::make_unique<Impl>()) {
  todo();
}
FwPreflopCfr::~FwPreflopCfr() = default;
void FwPreflopCfr::iterate(int64_t) { todo(); }
int64_t FwPreflopCfr::iterations() const { return 0; }
std::vector<double> FwPreflopCfr::average() const { todo(); }
const std::vector<double>& FwPreflopCfr::current() const { return impl_->sigma; }
std::array<double, 2> FwPreflopCfr::current_values() { todo(); }
double FwPreflopCfr::preflop_seconds() const { return 0; }

}  // namespace gs::mccfr::nlhe
