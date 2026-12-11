// The Omaha card abstraction: bucket tables keyed by PL1m's flush-dead merged index, in gs.abs/1 (gs_abs;
// PLO package PL9, docs/design/pl9.md §5-§6; the hold'em counterpart is abstraction.hpp).
//
// Per street the table holds one u16 per merged class (id space "merged", merged_index.hpp: board-major, a board
// class's classes are one contiguous range) of every **covered** board class: all of them for a full-size
// abstraction (entry = merged id), or a sorted list for a reduced one (one flop with its turns and rivers, test
// boards). A street's buckets are either global (turn, river: bucket = the entry) or board-local (flop: B_f
// buckets per canonical flop, bucket id = flop board class x B_f + entry, the same ids whatever the coverage).
//
// Identity and fingerprint as the hold'em file (gsabs_format.md §1, §3): sha256 of the canonical JSON identity,
// which names the id space ("merged", numbering version 1), K, n per street, the coverage, the bucket counts and
// the table sha256s; content-addressed files in the same cache directory. `Abstraction` (hold'em) refuses these
// files and this class refuses hold'em ones, each with a FormatError naming the other.
//
// For PL8's ES traversal: load once, share read-only (every const method is thread-safe; move-only), then per
// deal and street `prepare(board)` once (a MergedBoard and the board's table slice) and `bucket(prepared, hole)`
// per seat. For the browser and PL10: `board_buckets(board, out)` = every live hand of a board.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/merged_index.hpp"

namespace gs::cardabs {

inline constexpr uint32_t kMergedNumberingVersion = 1;
inline constexpr int kOmahaCells = 8;

struct OmahaBucketStat {
  uint64_t mass = 0;    // sum of class weights (raw (hand, board) pairs)
  uint64_t eq_sum = 0;  // sum of weight x class equity (u16, 65535 = 1)
};

struct OmahaStreetPart {
  bool board_local = false;
  uint32_t buckets_per_board = 0;  // board-local: B_f; global: 0
  uint32_t buckets = 0;            // global: bucket ids; board-local: set by the constructor (board classes x B_f)
  bool all_boards = true;
  std::vector<uint64_t> coverage;  // covered board classes, strictly ascending (empty when all_boards)
  std::vector<uint16_t> table;     // covered boards in coverage order, each board's local ids in order
  uint32_t dim = 0;                // feature dimension of the centroids (river 8, turn / flop 48)
  std::vector<uint16_t> centroids;              // rows x dim; rows = buckets (global) or covered x B_f
  std::vector<std::array<uint32_t, 2>> cells;   // groups x kOmahaCells x (base, k); groups 1 or covered boards
  std::vector<OmahaBucketStat> stats;           // rows
};

struct OmahaAbstractionParts {
  int hole_cards = 4;
  std::array<OmahaStreetPart, 3> streets;  // flop, turn, river
  std::string features_json = "{}";
  std::string clustering_json = "{}";
  std::string checks_json = "{}";
  std::string provenance_json;  // "" = omitted (reproducible bytes)
};

// A board prepared for lookups (cheap to copy; valid while the abstraction lives).
struct OmahaBoard {
  MergedBoard merged;
  const uint16_t* slice = nullptr;  // the board's table entries, by local id
  uint32_t base = 0;                // bucket id = base + entry (board-local streets: board class x B_f)
  uint64_t stat_row = 0;            // board-local: first stats row (first dense id) of the board; global: 0
  Street street = Street::kFlop;
};

// The three prepared boards of one dealt 5-card board (flop, turn, river): prepare once per deal, then
// street_buckets(deal, hole) per seat (PL8's ES traversal).
struct OmahaDeal {
  std::array<OmahaBoard, 3> streets;
};

class OmahaAbstraction {
 public:
  OmahaAbstraction() = default;
  explicit OmahaAbstraction(OmahaAbstractionParts parts);  // validates, hashes, fingerprints
  OmahaAbstraction(const OmahaAbstraction&) = delete;
  OmahaAbstraction& operator=(const OmahaAbstraction&) = delete;
  OmahaAbstraction(OmahaAbstraction&&) noexcept = default;
  OmahaAbstraction& operator=(OmahaAbstraction&&) noexcept = default;

  static OmahaAbstraction load(std::string_view fingerprint, const std::filesystem::path& dir = {},
                               const ReadOptions& opt = {});
  static OmahaAbstraction read_file(const std::filesystem::path& path, const ReadOptions& opt = {});
  static OmahaAbstraction from_bytes(std::string_view bytes, const ReadOptions& opt = {});
  // The header JSON only (preamble and header read, no table decoded; checks the magic, the version, the schema
  // and that the file is an Omaha one). For `gsabs plo-info` on full-size files.
  static std::string read_header_json(const std::filesystem::path& path);
  std::string to_bytes(std::string* header_out = nullptr) const;
  void write_file(const std::filesystem::path& path) const;  // atomic (temporary file, fsync, rename)

  bool empty() const { return fingerprint_.empty(); }
  const std::string& fingerprint() const { return fingerprint_; }
  std::string fingerprint_hex() const { return fingerprint_.size() > 7 ? fingerprint_.substr(7) : fingerprint_; }
  std::string file_name() const { return fingerprint_hex() + kFileExtension; }
  const std::string& identity_json() const { return identity_json_; }
  const std::string& header_json() const { return header_json_; }
  const OmahaAbstractionParts& parts() const { return parts_; }
  void set_provenance_json(std::string j) { parts_.provenance_json = std::move(j); }
  const std::string& table_sha256(Street s) const { return table_sha_[size_t(slot(s))]; }

  int hole_cards() const { return parts_.hole_cards; }
  // Bucket ids of a street (u32): global B, or board classes x B_f for a board-local street (whatever the
  // coverage: the ids stay the same across coverages, so a one-flop file reaches only B_f of them).
  uint32_t num_buckets(Street s) const { return part(s).buckets; }
  // Dense ids: the covered buckets only, numbered 0 .. num_dense_buckets(s) - 1 (the stats rows). Global
  // streets: the bucket ids themselves. Board-local streets: coverage position x B_f + local id, so storage
  // sized by num_dense_buckets (covered boards x B_f) instead of num_buckets fits reduced builds.
  uint32_t num_dense_buckets(Street s) const { return uint32_t(part(s).stats.size()); }
  // std::out_of_range for a bucket id outside the coverage (or >= num_buckets).
  uint32_t dense_bucket(Street s, uint32_t bucket) const;
  uint32_t dense_bucket(const OmahaBoard& b, const HoleCards& hole) const {
    return uint32_t(b.stat_row) + b.slice[b.merged.local(hole)];
  }
  bool board_local(Street s) const { return part(s).board_local; }
  uint32_t buckets_per_board(Street s) const { return part(s).buckets_per_board; }
  uint64_t num_classes(Street s) const { return part(s).table.size(); }  // table entries
  bool all_boards(Street s) const { return part(s).all_boards; }
  uint64_t covered_boards(Street s) const;
  std::span<const uint16_t> table(Street s) const { return part(s).table; }

  // Position of a board class in the street's coverage, -1 if not covered.
  int64_t coverage_position(Street s, uint64_t board_class) const;
  bool covers(std::span<const Card> board) const;  // 3-5 valid cards

  // Throws std::invalid_argument for an invalid board, std::out_of_range for one not covered.
  OmahaBoard prepare(std::span<const Card> board) const;
  // K distinct cards disjoint from the board (checked, std::invalid_argument).
  uint32_t bucket(const OmahaBoard& b, const HoleCards& hole) const {
    return b.base + b.slice[b.merged.local(hole)];
  }
  uint32_t bucket(std::span<const Card> hole, std::span<const Card> board) const;
  std::array<uint32_t, 3> street_buckets(std::span<const Card> hole, std::span<const Card> board5) const;
  OmahaDeal prepare_deal(std::span<const Card> board5) const;  // 5 cards; std::out_of_range if a street is not covered
  std::array<uint32_t, 3> street_buckets(const OmahaDeal& d, const HoleCards& hole) const {
    return {bucket(d.streets[0], hole), bucket(d.streets[1], hole), bucket(d.streets[2], hole)};
  }
  // Every live hand of the board (C(52 - n, K), ascending colex order: HandSpace::for_each_live).
  void board_buckets(std::span<const Card> board, std::span<uint32_t> out) const;
  void board_buckets(const OmahaBoard& b, std::span<uint32_t> out) const;

  // Statistics of a bucket id (global or board-local); throws std::out_of_range for an id outside the coverage.
  const OmahaBucketStat& bucket_stat(Street s, uint32_t bucket) const;
  double mean_equity(Street s, uint32_t bucket) const;
  uint32_t nonempty_buckets(Street s) const;

 private:
  const OmahaStreetPart& part(Street s) const { return parts_.streets[size_t(slot(s))]; }
  void finalize(bool verify, const std::array<std::string, 3>* known_sha = nullptr);
  OmahaAbstractionParts parts_;
  std::array<std::vector<uint64_t>, 3> slice_off_;  // list coverage: per covered board + 1
  std::array<std::string, 3> table_sha_;
  std::array<std::string, 3> coverage_sha_;
  std::string identity_json_, fingerprint_, header_json_;
};

// "plo4" / "plo5" / "plo6".
const char* omaha_variant_name(int hole_cards);
// The identity's indexer name of a gs.abs/1 header ("waugh2013" for hold'em files written before PL9, which have
// no such check), or "" when absent.
std::string gsabs_indexer_name(std::string_view header_json);

}  // namespace gs::cardabs
