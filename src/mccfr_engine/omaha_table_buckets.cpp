// PL9's tables behind CardBucketing (PL8 second slice): see omaha_table_buckets.hpp.
#include "mccfr_engine/omaha_table_buckets.hpp"

#include <cstring>
#include <span>
#include <stdexcept>
#include <type_traits>

namespace gs::mccfr::variant {

namespace {
static_assert(std::is_trivially_copyable_v<cardabs::OmahaBoard>, "OmahaBoard lives in a BoardState");
static_assert(sizeof(cardabs::OmahaBoard) <= sizeof(CardBucketing::BoardState::bytes),
              "BoardState too small for OmahaBoard");
static_assert(alignof(cardabs::OmahaBoard) <= 16, "BoardState alignment");

using cardabs::Street;
constexpr Street kStreet[3] = {Street::kFlop, Street::kTurn, Street::kRiver};
}  // namespace

TableBucketing::TableBucketing(std::shared_ptr<const cardabs::OmahaAbstraction> abs) : abs_(std::move(abs)) {
  if (!abs_ || abs_->empty()) throw std::invalid_argument("table_bucketing: an empty Omaha abstraction");
  all_ = true;
  for (int s = 0; s < 3; ++s) {
    dense_[size_t(s)] = abs_->num_dense_buckets(kStreet[s]);
    if (dense_[size_t(s)] == 0) throw std::invalid_argument("table_bucketing: a street without buckets");
    all_ = all_ && abs_->all_boards(kStreet[s]);
  }
}

void TableBucketing::prepare(int slot, const Card* board, BoardState& st) const {
  const cardabs::OmahaBoard b = abs_->prepare(std::span<const Card>(board, size_t(3 + slot)));
  std::memcpy(st.bytes, &b, sizeof b);
}

uint32_t TableBucketing::bucket(int, const HoleCards& h, const BoardState& st) const {
  cardabs::OmahaBoard b;
  std::memcpy(&b, st.bytes, sizeof b);
  return abs_->dense_bucket(b, h);
}

std::shared_ptr<const TableBucketing> table_bucketing(std::shared_ptr<const cardabs::OmahaAbstraction> abs) {
  return std::make_shared<TableBucketing>(std::move(abs));
}

}  // namespace gs::mccfr::variant
