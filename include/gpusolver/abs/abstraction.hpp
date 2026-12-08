// The postflop card abstraction of the blueprint: bucket tables per street and the gs.abs/1 file
// (gs_abs; docs/design/mc9.md, docs/design/gsabs_format.md, preflop_scope.md §5).
//
// An abstraction maps every canonical (Waugh-indexed, imperfect-recall) hand of a postflop street to a
// bucket:
//   flop  [2,3]  1,286,792 classes      turn [2,4]  13,960,050      river [2,5]  123,156,254
// (hand_indexer.hpp: own hole cards as round 0, the board as one set). Preflop stays lossless (169 classes).
// The index depends only on the seat's own cards and the board, so one abstraction serves every seat count.
// Because the tables are indexed by suit-isomorphism classes, the map is invariant under suit permutations
// (the precondition of the exact-engine measurements, preflop_scope.md §5.6).
//
// Identity: `fingerprint()` = "sha256:" + sha256 of the canonical JSON `identity` object of the header, which
// holds the indexer, and per street the class count, the bucket count and the sha256 of the bucket table
// (u16 little-endian). Two files with the same tables have the same fingerprint whatever produced them
// (seed, thread count, machine, commit). Blueprints refer to an abstraction by it (mccfr.md §6
// `abstraction.fingerprint`, gsol_format.md §8 header `abstraction`).
//
// Use from the MCCFR traversal (MC10): load once (`read_file`), share read-only between threads (every method
// is const and thread-safe), and per seat and street either
//   bucket(hole, board)                   one lookup (index ~40 ns + one table read)
//   street_buckets(hole, board5)          flop, turn and river buckets of one dealt board at once
//   bucket_of_index(street, index)        when the caller already has the hand index
// For a whole board (the exact-engine bridge, the browser): board_buckets(board, out[1326]).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs::cardabs {

enum class Street : uint8_t { kFlop = 1, kTurn = 2, kRiver = 3 };  // C1 numbering
inline constexpr std::array<Street, 3> kStreets = {Street::kFlop, Street::kTurn, Street::kRiver};
constexpr int slot(Street s) { return int(s) - 1; }
const char* street_name(Street s);             // "flop" | "turn" | "river"
inline constexpr uint16_t kNoBucket = 0xFFFF;  // board_buckets: a combo that collides with the board

inline constexpr char kMagic[6] = {'G', 'S', 'A', 'B', 'S', '\0'};
inline constexpr uint32_t kVersion = 1;
inline constexpr const char* kSchema = "gs.abs/1";
inline constexpr const char* kFileExtension = ".gsabs";

class FormatError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Statistics of one bucket, exact integer sums: mass = sum of orbit sizes (raw hands), hs_sum = sum over
// those hands of the street's hand-strength sum (river: hs2; turn / flop: hs2 summed over the runouts).
struct BucketStat {
  uint64_t mass = 0;
  uint64_t hs_sum = 0;
};

// Everything an abstraction holds. The pipeline (build.hpp) fills it; tests may build small ones with
// `full_size = false` (no card lookups then).
struct AbstractionParts {
  struct StreetPart {
    uint32_t buckets = 0;
    std::vector<uint16_t> table;  // class index -> bucket
    uint32_t centroid_dim = 0;
    std::vector<uint16_t> centroids;  // buckets x centroid_dim (the features' fixed point)
    std::vector<BucketStat> stats;    // per bucket
    uint32_t hs_denominator = 1;      // mean equity of a bucket = hs_sum / (mass x hs_denominator)
  };
  std::array<StreetPart, 3> streets;                 // flop, turn, river
  std::array<uint8_t, 169> ochs_cluster_of_class{};  // river feature: opponent cluster of each grid class
  std::vector<uint16_t> ochs_centres;                // ochs_k x 48
  uint32_t ochs_k = 0;
  // Header members other than identity / fingerprint / sections (canonical JSON objects, may be "{}"):
  std::string features_json = "{}";
  std::string clustering_json = "{}";
  std::string checks_json = "{}";
  std::string provenance_json;  // "" = omitted (then the file bytes are reproducible)
  bool full_size = true;        // tables must have the indexers' class counts
};

struct ReadOptions {
  // Recompute every section's sha256 and the bucket tables' sha256 (about 2 s at full size). Off: only the
  // structural checks, bucket-id bounds and fingerprint = sha256(identity); the table hashes are trusted.
  bool verify = true;
  bool require_full_size = true;
};

class Abstraction {
 public:
  Abstraction() = default;
  explicit Abstraction(AbstractionParts parts);  // validates, hashes the tables, computes the fingerprint

  static Abstraction read_file(const std::filesystem::path& path, const ReadOptions& opt = {});
  static Abstraction from_bytes(std::string_view bytes, const ReadOptions& opt = {});
  std::string to_bytes() const;
  // Atomic: writes <path>.tmp-<pid>, then renames.
  void write_file(const std::filesystem::path& path) const;

  bool empty() const { return fingerprint_.empty(); }
  const std::string& fingerprint() const { return fingerprint_; }  // "sha256:<64 hex>"
  std::string fingerprint_hex() const;                             // the 64 hex digits
  std::string file_name() const { return fingerprint_hex() + kFileExtension; }
  const std::string& identity_json() const { return identity_json_; }
  // The header JSON of the file this was read from, or of the last to_bytes() (empty before; not to be read
  // while another thread runs to_bytes()).
  const std::string& header_json() const { return header_json_; }
  const AbstractionParts& parts() const { return parts_; }
  // Provenance (git, machine, timings) is outside the identity: setting it never changes the fingerprint.
  void set_provenance_json(std::string j) { parts_.provenance_json = std::move(j); }
  const std::string& table_sha256(Street s) const { return table_sha_[size_t(slot(s))]; }

  uint32_t num_buckets(Street s) const { return parts_.streets[size_t(slot(s))].buckets; }
  uint64_t num_classes(Street s) const { return parts_.streets[size_t(slot(s))].table.size(); }
  std::span<const uint16_t> table(Street s) const { return parts_.streets[size_t(slot(s))].table; }
  uint16_t bucket_of_index(Street s, uint64_t index) const {
    return parts_.streets[size_t(slot(s))].table[index];
  }
  // Bucket of a hole pair on a 3-, 4- or 5-card board (the street is the board size). Cards must be distinct
  // (throws std::invalid_argument otherwise, as RoundIndexer::index). Needs a full-size abstraction.
  uint16_t bucket(Hole h, std::span<const Card> board) const;
  // Flop, turn and river buckets of `h` on the 5 cards board5 (flop = board5[0..2], turn adds board5[3]).
  std::array<uint16_t, 3> street_buckets(Hole h, std::span<const Card> board5) const;
  // out[combo] (1,326 entries, combos.hpp order) for a 3-5 card board; kNoBucket for combos on the board.
  void board_buckets(std::span<const Card> board, std::span<uint16_t> out) const;
  // Mean equity (against a uniformly random hand, at showdown) of a bucket's hands.
  double mean_equity(Street s, uint32_t bucket) const;
  // Buckets with at least one class.
  uint32_t nonempty_buckets(Street s) const;

 private:
  // Validates, then hashes the tables (or takes `known_sha`, the header's claim, when not verifying).
  void finalize(bool check_full, const std::array<std::string, 3>* known_sha = nullptr);
  AbstractionParts parts_;
  std::array<std::string, 3> table_sha_;
  std::string identity_json_, fingerprint_;
  mutable std::string header_json_;  // the file's header: set by from_bytes and by to_bytes
};

// Default cache directory of generated abstractions: $GPUSOLVER_ABS_DIR if set, else
// ~/Library/Caches/gpusolver/abstractions (macOS) or ${XDG_CACHE_HOME:-~/.cache}/gpusolver/abstractions.
// Files are named <fingerprint hex>.gsabs (content-addressed).
std::filesystem::path default_cache_dir();
// The file of `fingerprint` ("sha256:<hex>" or bare hex) in `dir` (default_cache_dir() if empty).
std::filesystem::path cache_path(std::string_view fingerprint, const std::filesystem::path& dir = {});

// ---- Flop canonicalization (the 1,755 flop classes of flop_indexer(), the blueprint's flop roots).
struct FlopClass {
  std::array<Card, 3> cards{};  // canonical representative, descending
  uint8_t multiplicity = 0;     // raw flops in the class (sum 22,100)
};
inline constexpr uint32_t kFlopBoardClasses = 1755;
const std::vector<FlopClass>& canonical_flops();  // index order of flop_indexer()
struct CanonicalFlop {
  uint16_t id = 0;                     // index into canonical_flops()
  std::array<uint8_t, 4> suit_perm{};  // perm[old suit] = canonical suit
};
CanonicalFlop canonical_flop(std::span<const Card> flop3);

std::string sha256_hex(const void* data, size_t size);

}  // namespace gs::cardabs
