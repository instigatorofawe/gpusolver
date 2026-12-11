// PL9's tables behind CardBucketing (PL8 second slice): see omaha_table_buckets.hpp.
#include "mccfr_engine/omaha_table_buckets.hpp"

#include <cstring>
#include <nlohmann/json.hpp>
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
constexpr const char* kStreetName[3] = {"flop", "turn", "river"};

// The loaded size of one street's part: u16 table entries and centroid values, the stats rows, the (base, k) cells
// of each group and the covered board list.
uint64_t part_bytes(uint64_t classes, uint64_t rows, uint64_t dim, uint64_t groups, uint64_t coverage) {
  return 2 * classes + 2 * rows * dim + sizeof(cardabs::OmahaBucketStat) * rows +
         sizeof(std::array<uint32_t, 2>) * uint64_t(cardabs::kOmahaCells) * groups + sizeof(uint64_t) * coverage;
}
}  // namespace

TableBucketing::TableBucketing(std::shared_ptr<const cardabs::OmahaAbstraction> abs) : abs_(std::move(abs)) {
  if (!abs_ || abs_->empty()) throw std::invalid_argument("table_bucketing: an empty Omaha abstraction");
  all_ = true;
  for (int s = 0; s < 3; ++s) {
    dense_[size_t(s)] = abs_->num_dense_buckets(kStreet[s]);
    if (dense_[size_t(s)] == 0) throw std::invalid_argument("table_bucketing: a street without buckets");
    all_ = all_ && abs_->all_boards(kStreet[s]);
    const cardabs::OmahaStreetPart& p = abs_->parts().streets[size_t(s)];
    bytes_ += 2 * p.table.size() + 2 * p.centroids.size() + sizeof(cardabs::OmahaBucketStat) * p.stats.size() +
              sizeof(std::array<uint32_t, 2>) * p.cells.size() + sizeof(uint64_t) * p.coverage.size();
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

TableHeaderInfo table_header_info(const std::string& header_json) {
  using nlohmann::json;
  const json h = json::parse(header_json, nullptr, false);
  if (!h.is_object()) throw std::invalid_argument("gs.abs: the header is not JSON");
  TableHeaderInfo r;
  try {
    r.fingerprint = h.at("fingerprint").get<std::string>();
    const json& id = h.at("identity");
    if (id.at("indexer").at("name").get<std::string>() != "merged")
      throw std::invalid_argument("gs.abs: not an Omaha (merged index) table");
    r.hole_cards = id.at("indexer").at("hole_cards").get<int>();
    r.covers_all = true;
    for (int s = 0; s < 3; ++s) {
      const json& st = id.at("streets").at(kStreetName[s]);
      const bool board_local = st.at("scope").get<std::string>() == "board";
      const uint64_t covered = st.at("board_classes").get<uint64_t>();
      const bool all = st.at("coverage").get<std::string>() == "all";
      const uint64_t rows = board_local ? covered * st.at("buckets_per_board").get<uint64_t>()
                                        : st.at("buckets").get<uint64_t>();
      if (rows == 0 || rows > UINT32_MAX) throw std::invalid_argument("gs.abs: bucket count out of range");
      r.dense[size_t(s)] = uint32_t(rows);
      r.covers_all = r.covers_all && all;
      r.table_bytes += part_bytes(st.at("classes").get<uint64_t>(), rows,
                                  h.at("streets").at(kStreetName[s]).at("dim").get<uint64_t>(),
                                  board_local ? covered : 1, all ? 0 : covered);
    }
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("gs.abs: header: ") + e.what());
  }
  return r;
}

std::filesystem::path table_file(const std::string& fingerprint, const std::string& file_hint) {
  if (!file_hint.empty() && std::filesystem::is_regular_file(file_hint)) return file_hint;
  std::filesystem::path dir;
  if (!file_hint.empty() && std::filesystem::is_directory(file_hint)) dir = file_hint;
  return cardabs::cache_path(cardabs::normalize_fingerprint(fingerprint), dir);
}

}  // namespace gs::mccfr::variant
