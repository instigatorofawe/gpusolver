// PL9's Omaha abstraction tables behind the variant game's CardBucketing seam (PL8 second slice; docs/design/pl8.md
// §10.2): the adapter from cardabs::OmahaAbstraction (gpusolver/abs/omaha_abstraction.hpp) to CardBucketing.
//
// Bucket ids are the table's **dense** ids (OmahaAbstraction::dense_bucket): covered buckets only, numbered from 0,
// so buckets(slot) = num_dense_buckets(street). A full-size table's board-local flop has board classes x B_f ids
// (112,320 at PLO4 / 64) either way; a reduced table (one flop and its turn / river closure) has B_f flop ids
// instead of 112,320, so a blueprint's postflop store is sized by what the table covers. Turn and river are global
// streets: dense id = bucket id.
//
// prepare() stores the street's OmahaBoard (MergedBoard + the board's table slice, trivially copyable, 128 bytes)
// in the BoardState; it throws std::out_of_range for a board the table does not cover. A game dealt from a
// reduced table must therefore deal only covered boards (MC11c `flops` restricted to covered flops whose turn and
// river closure is covered: OmahaBuildConfig::flops coverage); covers_all() says whether any board will do. The
// abstraction must outlive nothing: the adapter shares ownership. Const and thread-safe.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include "gpusolver/abs/omaha_abstraction.hpp"
#include "mccfr_engine/kcard_buckets.hpp"

namespace gs::mccfr::variant {

class TableBucketing final : public CardBucketing {
 public:
  // Throws std::invalid_argument for a null or empty abstraction.
  explicit TableBucketing(std::shared_ptr<const cardabs::OmahaAbstraction> abs);

  int hole_cards() const override { return abs_->hole_cards(); }
  uint32_t buckets(int slot) const override { return dense_[size_t(slot)]; }
  const std::string& fingerprint() const override { return abs_->fingerprint(); }
  void prepare(int slot, const Card* board, BoardState& st) const override;
  uint32_t bucket(int slot, const HoleCards& h, const BoardState& st) const override;
  using CardBucketing::bucket;  // the prepare + bucket convenience

  // Every street covers every board class (a full-size table).
  bool covers_all() const { return all_; }
  const cardabs::OmahaAbstraction& abstraction() const { return *abs_; }
  const std::shared_ptr<const cardabs::OmahaAbstraction>& shared() const { return abs_; }
  // Memory of the loaded table (bucket tables, centroids, cells, stats, coverage lists): the backend's memory figure.
  uint64_t table_bytes() const { return bytes_; }

 private:
  std::shared_ptr<const cardabs::OmahaAbstraction> abs_;
  std::array<uint32_t, 3> dense_{};
  bool all_ = false;
  uint64_t bytes_ = 0;
};

std::shared_ptr<const TableBucketing> table_bucketing(std::shared_ptr<const cardabs::OmahaAbstraction> abs);

// What nlhe_mccfr's estimate needs of a gs.abs/1 Omaha table without loading it (pl8.md §10.10): read from the
// header alone (cardabs::OmahaAbstraction::read_header_json; a full-size PLO4 table is gigabytes).
struct TableHeaderInfo {
  std::string fingerprint;
  int hole_cards = 0;
  std::array<uint32_t, 3> dense{};  // TableBucketing::buckets per street: the blueprint's postflop bucket counts
  bool covers_all = false;          // TableBucketing::covers_all
  uint64_t table_bytes = 0;         // TableBucketing::table_bytes once loaded
};
// std::invalid_argument for a header that is not an Omaha gs.abs/1 one.
TableHeaderInfo table_header_info(const std::string& header_json);
// The file the backend reads for `fingerprint`: `file_hint` when it names a file, else the fingerprint's cache path in
// the hint's directory (or the default cache directory). The file may not exist.
std::filesystem::path table_file(const std::string& fingerprint, const std::string& file_hint);

}  // namespace gs::mccfr::variant
