// Exact preflop all-in equity tables over the 169 hand classes (gs_equity; docs/design/mc2t.md,
// preflop_scope.md §4.2, §6 V0).
//
// Every table is exact: it is built from integer counts (wins and ties over every deal and every board, by
// enumeration), and a stored f64 value is one correctly rounded division of two integers below 2^53, so a
// table is bit-identical on every machine and for every thread count, and its sha256 is a constant
// (kSha256 below; the generator is gs_equity_tables, generate.hpp).
//
// clang-format off
//   table            entries                    content
//   HuClassTable     14,365 class pairs i <= j  deals and seat-i half-points (2 x wins + ties), heads-up
//   HuComboTable     878,475 combo pairs x < y  half-points of combo x against combo y (812,175 disjoint
//                                               pairs; the 66,300 overlapping pairs are 0)
//   ThreewayTable    818,805 class triples      deals per seating and the three pot shares (colex slots)
//   DeadClassTable   14,196 x 169               E2[i, j | k]: heads-up equity of i (i < j) against j when a
//                                               third player holds class k (its cards are dead)
// clang-format on
//
// Conventions shared with the portfolio lookups (only class-level data is compared, mc2t.md §4):
//  * Classes are the 13 x 13 grid of hand_classes.hpp ("AA" = 0, "AKs" = 1, "AKo" = 13, "22" = 168).
//  * Deal counts are per seating: deals(i, j) = ordered deals with seat 0 in class i and seat 1 in class j
//    (sum over all 169 x 169 = C(52,2) C(50,2) = 1,624,350); threeway deals(a, b, c) = deals with seats 0, 1,
//    2 in classes a, b, c (sum over every ordered triple = 1,832,266,800). A deal is uniform: every disjoint
//    assignment of combos, then every board of the remaining cards (C(48,5) heads-up, C(46,5) three-way).
//  * Three-way shares are pot shares with ties split equally (2-way 1/2, 3-way 1/3), in colex_triple order
//    (ascending class), summing to 1; impossible triples (deals 0: two identical pairs and a third hand of
//    the same rank) are stored as 0.
//  * Side pots and two-player showdowns among three players are not modeled here: these are all-in shares of
//    one pot (the `independent_classes` validation mode, mccfr.md §2.3).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/equity/colex.hpp"

namespace gs {
class ThreadPool;
}

namespace gs::equity {

inline constexpr uint64_t kBoardsHu = 1'712'304;                  // C(48,5): boards after a heads-up deal
inline constexpr uint64_t kBoardsThreeway = 1'370'754;            // C(46,5)
inline constexpr uint64_t kRiverBoards = 2'598'960;               // C(52,5)
inline constexpr uint64_t kHuOrderedDeals = 1'624'350;            // C(52,2) C(50,2)
inline constexpr uint64_t kThreewayOrderedDeals = 1'832'266'800;  // C(52,2) C(50,2) C(48,2)
inline constexpr uint32_t kComboPairs = 878'475;                  // C(1326, 2): x < y
inline constexpr uint32_t kDisjointComboPairs = 812'175;          // C(52,2) C(50,2) / 2
inline constexpr uint64_t kDeadClassEntries = uint64_t(kClassPairsStrict) * kClasses;  // 2,399,124

// Row-major upper triangle of the 1326 x 1326 combo matrix (combos.hpp order), x < y.
constexpr uint32_t combo_pair_index(int x, int y) {
  return uint32_t(x * kNumCombos - x * (x + 1) / 2 + (y - x - 1));
}

// --- Deal counts (exact, board independent) ------------------------------------------------------------

// [i * 169 + j]: ordered heads-up deals with seat 0 in class i, seat 1 in class j. Symmetric.
std::vector<uint32_t> hu_class_deals();
// [(a * 169 + b) * 169 + c]: deals for the seating (a, b, c). Symmetric under any permutation.
std::vector<uint32_t> threeway_class_deals_dense();
// Whether three classes can be dealt at once (no rank needs more than four cards); deals > 0 iff true.
bool class_triple_possible(int a, int b, int c);

// --- Tables --------------------------------------------------------------------------------------------

struct HuClassTable {
  std::vector<uint32_t> deals;        // [pair_index(i, j)], i <= j
  std::vector<uint32_t> half_points;  // [pair_index(i, j)]: seat i, summed over its deals and boards
  // Equity of the seat holding class i against class j (any order; 0.5 on the diagonal).
  double equity(int i, int j) const;
  uint32_t deals_of(int i, int j) const { return deals[i <= j ? pair_index(i, j) : pair_index(j, i)]; }
};

struct HuComboTable {
  std::vector<uint32_t> half_points;  // [combo_pair_index(x, y)], x < y: combo x against combo y, all boards
  // Equity of combo x against combo y (disjoint, any order).
  double equity(int x, int y) const;
};

struct ThreewayTable {
  std::vector<uint16_t> deals;                // [colex_index(a, b, c)], per seating
  std::vector<std::array<double, 3>> shares;  // [colex_index(a, b, c)], colex_triple order
  // Pot share of the seat holding class a against classes b and c (any order of b, c); 0 if impossible.
  double share(int a, int b, int c) const;
};

struct DeadClassTable {
  std::vector<double> e2;  // [pair_index_strict(i, j) * 169 + k], i < j
  // Heads-up equity of class i against class j with a third hand of class k dead (any i, j; 0.5 if i == j);
  // 0 for an impossible triple (class_triple_possible false).
  double equity(int i, int j, int k) const;
};

// --- Files ---------------------------------------------------------------------------------------------
//
// Binary, little-endian: 8-byte magic "GSEQTBL\0", u32 version (1), u32 kind (TableKind), u64 entries, u64
// payload bytes, payload:
//   kHuClass    u32 deals[14,365], u32 half_points[14,365]
//   kHuCombo    u32 half_points[878,475]
//   kThreeway   u16 deals[818,805], f64 shares[818,805][3]
//   kDeadClass  f64 e2[14,196 * 169]
enum class TableKind : uint32_t { kHuClass = 1, kHuCombo = 2, kThreeway = 3, kDeadClass = 4 };

std::string_view table_file_name(TableKind kind);  // "hu_class.gseq", ...
// The sha256 of each table file as the generator writes it (mc2t.md §5 lists them and the sizes).
std::string_view expected_sha256(TableKind kind);

void write_table(const std::filesystem::path& path, const HuClassTable& t);
void write_table(const std::filesystem::path& path, const HuComboTable& t);
void write_table(const std::filesystem::path& path, const ThreewayTable& t);
void write_table(const std::filesystem::path& path, const DeadClassTable& t);
// Readers throw std::runtime_error on a missing file, a wrong header or a short payload.
HuClassTable read_hu_class(const std::filesystem::path& path);
HuComboTable read_hu_combo(const std::filesystem::path& path);
ThreewayTable read_threeway(const std::filesystem::path& path);
DeadClassTable read_dead_class(const std::filesystem::path& path);

std::string sha256_file(const std::filesystem::path& path);  // lower-case hex
std::string sha256_bytes(const void* data, size_t size);

// --- Cache ---------------------------------------------------------------------------------------------
//
// The large tables are not in the repository (mc2t.md §5): they are generated on demand into a cache
// directory and verified by sha256. Directory: $GPUSOLVER_EQUITY_DIR if set, else
// ~/Library/Caches/gpusolver/equity (macOS) or ${XDG_CACHE_HOME:-~/.cache}/gpusolver/equity (Linux).
std::filesystem::path default_cache_dir();

struct EnsureOptions {
  std::filesystem::path dir;                    // empty: default_cache_dir()
  ThreadPool* pool = nullptr;                   // for generation; nullptr: a temporary pool, all cores
  bool generate = true;                         // false: throw if the file is missing or its hash differs
  // The three-way and E2 tables (kThreeway, kDeadClass: minutes on every core, about 140 MB) are generated
  // only when the caller opts in here as well (user decision 2026-12-07, mc2t.md §9 question 2): library
  // calls never generate them silently. Without it a missing or different file throws, naming the command
  // to run (`gs_equity_tables generate --tables threeway`). Tools that generate on request
  // (gs_equity_tables generate, pushfold_ref --generate) and tests set it. The heads-up tables (seconds)
  // follow `generate` alone.
  bool generate_threeway = false;
  std::function<void(const std::string&)> log;  // progress and decisions; may be empty
};
// The message of the error ensure_table throws for a missing three-way or E2 table without
// EnsureOptions::generate_threeway: names the file, the directory and the generating command.
std::string threeway_missing_message(const std::filesystem::path& path);
// Path of a verified table file: present with the expected hash, else generated (the three-way generator
// writes kThreeway and kDeadClass together, the heads-up sweep kHuClass and kHuCombo together) when the
// options allow it (`generate`, and `generate_threeway` for the three-way pair). Generation
// is serialized per table pair, across the threads of a process (a mutex) and across processes (flock on
// <dir>/.lock.hu or .lock.threeway): a second caller waits and then finds the verified file.
std::filesystem::path ensure_table(TableKind kind, const EnsureOptions& opt = {});

}  // namespace gs::equity
