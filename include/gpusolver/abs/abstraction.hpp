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
// Use from the MCCFR traversal (MC10): load once (`load(fingerprint)`, which checks that the file holds the
// requested abstraction), share read-only between threads (every const method is thread-safe; the object is
// move-only, so it is never copied by accident), and per seat and street either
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
  // Move-only: the tables are about 277 MB at full size.
  Abstraction(const Abstraction&) = delete;
  Abstraction& operator=(const Abstraction&) = delete;
  Abstraction(Abstraction&&) noexcept = default;
  Abstraction& operator=(Abstraction&&) noexcept = default;

  // The abstraction `fingerprint` ("sha256:<hex>" or bare hex) from its content-addressed file in `dir`
  // (default_cache_dir() if empty). Throws FormatError when the file holds another abstraction (renamed or
  // mis-cached), std::runtime_error when it is absent.
  static Abstraction load(std::string_view fingerprint, const std::filesystem::path& dir = {},
                          const ReadOptions& opt = {});
  static Abstraction read_file(const std::filesystem::path& path, const ReadOptions& opt = {});
  static Abstraction from_bytes(std::string_view bytes, const ReadOptions& opt = {});
  std::string to_bytes(std::string* header_out = nullptr) const;
  // Atomic: writes and fsyncs <path>.tmp-<pid>, then renames; the temporary file is removed on failure.
  void write_file(const std::filesystem::path& path) const;

  bool empty() const { return fingerprint_.empty(); }
  const std::string& fingerprint() const { return fingerprint_; }  // "sha256:<64 hex>"
  std::string fingerprint_hex() const;                             // the 64 hex digits
  std::string file_name() const { return fingerprint_hex() + kFileExtension; }
  const std::string& identity_json() const { return identity_json_; }
  // The header JSON of the file this was read from (empty for an abstraction built in memory; to_bytes()
  // returns the header of what it writes in `header_out`).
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
  std::string header_json_;  // the file's header: set by from_bytes only
};

// UA7 (docs/design/ua7.md §2.1): what a gs.abs/1 file is, from its preamble and header only (a few KB read): the
// magic, version and schema, every section inside the file, and the fingerprint = sha256 of the identity are
// checked (FormatError otherwise, std::runtime_error when the file cannot be read); the tables are neither read
// nor hashed (Abstraction::load and `gsabs verify` do that).
struct AbstractionSummary {
  std::string fingerprint;                 // "sha256:<64 hex>"
  std::array<uint32_t, 3> buckets{};       // flop, turn, river
  std::array<uint64_t, 3> classes{};
  std::string preset;                      // clustering.preset ("bringup", ..., "custom")
  std::string seed;                        // clustering.seed (decimal)
  std::array<uint32_t, 3> max_iters{}, iterations{};
  std::string created;                     // provenance.created ("" without provenance)
  uint64_t file_bytes = 0;
};
AbstractionSummary read_summary(const std::filesystem::path& path);

// The canonical "sha256:<64 lowercase hex>" form of a fingerprint given as that or as bare hex; throws
// std::invalid_argument for anything else.
std::string normalize_fingerprint(std::string_view fingerprint);

// Default cache directory of generated abstractions: $GPUSOLVER_ABS_DIR if set, else
// ~/Library/Caches/gpusolver/abstractions (macOS) or ${XDG_CACHE_HOME:-~/.cache}/gpusolver/abstractions.
// Files are named <fingerprint hex>.gsabs (content-addressed).
std::filesystem::path default_cache_dir();
// The file of `fingerprint` ("sha256:<hex>" or bare hex) in `dir` (default_cache_dir() if empty).
std::filesystem::path cache_path(std::string_view fingerprint, const std::filesystem::path& dir = {});
// UA3 (docs/design/ua3.md): the marker `gsabs build --preset P` keeps in its output folder (`dir`, default_cache_dir()
// if empty) while it builds P there: "<P>.gsabs-building", its modification time refreshed as the build logs. A
// preset's fingerprint is known only once its tables exist, so the app shows "building" by preset while the marker
// is recent (a crashed build leaves a stale marker, which ages out).
std::filesystem::path build_marker_path(std::string_view preset, const std::filesystem::path& dir = {});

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
