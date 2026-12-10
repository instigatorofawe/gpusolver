// MC11c step 2: the flop-root coupling of the full-width trainer (fw_coupling.hpp). STUB until work unit U2 lands.
#include "mccfr_engine/fw_coupling.hpp"

#include <stdexcept>

#include "gpusolver/solver_tied.hpp"

namespace gs::mccfr::nlhe {

namespace {
[[noreturn]] void todo() { throw std::logic_error("TiedRootValues: not implemented yet (MC11c work unit U2)"); }
}  // namespace

pushfold::ClassTables flop_set_class_tables(std::span<const GameSettings::Flop>, ThreadPool*, double) { todo(); }

struct TiedRootValues::Impl {
  std::vector<int32_t> nodes;
};

TiedRootValues::TiedRootValues(const pushfold::ClassGame&, const GameSettings&, FwPostflopOptions)
    : impl_(std::make_unique<Impl>()) {
  todo();
}
TiedRootValues::~TiedRootValues() = default;
const std::vector<int32_t>& TiedRootValues::root_nodes() const { return impl_->nodes; }
void TiedRootValues::begin_iteration() { todo(); }
void TiedRootValues::end_iteration() { todo(); }
void TiedRootValues::seat_rows(int, std::span<const double>, bool, std::span<double>) { todo(); }
int TiedRootValues::roots() const { return 0; }
int TiedRootValues::flops() const { return 0; }
std::vector<float> TiedRootValues::average_postflop() const { todo(); }
std::vector<float> TiedRootValues::current_postflop() const { todo(); }
const TiedTrainer& TiedRootValues::tied(int) const { todo(); }
FwPostflopStats TiedRootValues::stats() const { return {}; }
uint64_t TiedRootValues::table_bytes() const { return 0; }
uint64_t TiedRootValues::memory_bytes() const { return 0; }

}  // namespace gs::mccfr::nlhe
