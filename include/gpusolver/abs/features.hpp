// Card-abstraction features (gs_abs; docs/design/mc9.md §2, preflop_scope.md §5.2): one feature vector per
// canonical (Waugh-indexed, imperfect-recall) hand of each postflop street.
//
//   River [2,5]  OCHS-8: equity against each of 8 opponent clusters of the 169 preflop classes, u16 fixed
//   point
//                (65535 = 1). The clusters come from k-means (EMD) on the classes' river hand-strength
//                histograms over all boards.
//   Turn  [2,4]  48-bin histogram of the river hand strength over the 46 rivers, stored as its cumulative
//                histogram (CDF) in u16 fixed point: cdf[i] = (count of bins <= i) x 1424 (46 x 1424 =
//                65,504).
//   Flop  [2,3]  the same histogram over the 1,081 turn-river runouts: cdf x 60 (1,081 x 60 = 64,860).
//
// "River hand strength" hs2 of a hand (hole, 5-card board): 2 x wins + ties against the 990 opponent hole
// pairs that do not share a card (a uniformly random opponent hand), an integer in [0, 1980]; equity =
// hs2 / 1980. Its histogram bin is min(47, hs2 x 48 / 1980). All features are exact integers: no floating
// point anywhere, so they are bitwise identical on every machine and thread count.
//
// Weights: the orbit size of a canonical hand (the number of raw (hole, board) hands it stands for, 1-24);
// the clustering weights points by it.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"

namespace gs {
class ThreadPool;
}

namespace gs::cardabs {

inline constexpr int kHistBins = 48;
inline constexpr uint32_t kHs2Max = 1980;  // 2 x 990
inline constexpr int kOchsClusters = 8;
inline constexpr uint32_t kFlopCdfScale = 60;    // x 1,081 runouts = 64,860
inline constexpr uint32_t kTurnCdfScale = 1424;  // x 46 rivers = 65,504
inline constexpr uint32_t kFlopRunouts = 1081, kTurnRunouts = 46;
inline constexpr uint64_t kFlopClasses = 1'286'792, kTurnClasses = 13'960'050, kRiverClasses = 123'156'254;
inline constexpr uint64_t kRiverBoardClasses = 134'459;
inline constexpr uint64_t kRawFlopHands = 25'989'600;      // C(52,3) x C(49,2)
inline constexpr uint64_t kRawTurnHands = 305'377'800;     // C(52,4) x C(48,2)
inline constexpr uint64_t kRawRiverHands = 2'809'475'760;  // C(52,5) x C(47,2)
inline constexpr int kLiveCombos = 1081;                   // C(47,2) hole pairs on a 5-card board
inline constexpr uint16_t kOchsBlocked = 32768;  // OCHS value when every combo of a cluster is blocked

constexpr int hs_bin(uint32_t hs2) {
  const uint32_t b = hs2 * uint32_t(kHistBins) / kHs2Max;
  return b > uint32_t(kHistBins - 1) ? kHistBins - 1 : int(b);
}

// u16 fixed-point equity of `num` half-points against `den` opponents (num / (2 den)), rounded half up;
// kOchsBlocked when den = 0.
constexpr uint16_t ochs_value(uint32_t num, uint32_t den) {
  return den == 0 ? kOchsBlocked : uint16_t((uint64_t(num) * 65535 + den) / (2 * uint64_t(den)));
}

// ---- Board kernel (river): every live hole pair on one 5-card board at once.
struct BoardStrength {
  int live = 0;                             // 1081
  std::array<Hole, kLiveCombos> holes{};    // live hole pairs in combo order (combos.hpp)
  std::array<uint16_t, kLiveCombos> hs2{};  // hand strength vs a uniform opponent
  // Per live hole and cluster (row-major, `clusters` per hole): num = 2 wins + ties, den = opponents.
  std::vector<uint32_t> num, den;
  int clusters = 0;
};
// cluster_of_combo: 1,326 entries (cluster id < clusters), or empty for one cluster. Exact; rank sort and an
// inclusion-exclusion over shared cards (the opponents holding a or b are subtracted, the hero added back).
void board_strength(std::span<const Card> board5, std::span<const uint8_t> cluster_of_combo, int clusters,
                    BoardStrength& out);

// ---- Per-class histogram builders, shared by the pipeline (table lookups) and the tests (direct values).
// Turn: cards = {h0, h1, b0, b1, b2, b3}; hs2_of(river7) returns the hs2 of {h0, h1, b0..b3, r}.
template <class Hs2Of>
void turn_hist(const Card* cards, Hs2Of&& hs2_of, uint32_t* hist, uint32_t& hs_sum) {
  CardMask used = 0;
  for (int i = 0; i < 6; ++i) used |= card_bit(cards[i]);
  Card c7[7];
  for (int i = 0; i < 6; ++i) c7[i] = cards[i];
  for (int b = 0; b < kHistBins; ++b) hist[b] = 0;
  hs_sum = 0;
  for (Card r = 0; r < kNumCards; ++r) {
    if (used & card_bit(r)) continue;
    c7[6] = r;
    const uint32_t v = hs2_of(c7);
    ++hist[hs_bin(v)];
    hs_sum += v;
  }
}
// Flop: cards = {h0, h1, f0, f1, f2}; turn_of(cards6, hist, sum) gives the turn histogram of
// {h0, h1, f0, f1, f2, t}. Every unordered runout {t, r} is reached twice (t then r, r then t), so the
// result is half the sum (exact: every count is even).
template <class TurnOf>
void flop_hist(const Card* cards, TurnOf&& turn_of, uint32_t* hist, uint32_t& hs_sum) {
  CardMask used = 0;
  for (int i = 0; i < 5; ++i) used |= card_bit(cards[i]);
  Card c6[6];
  for (int i = 0; i < 5; ++i) c6[i] = cards[i];
  for (int b = 0; b < kHistBins; ++b) hist[b] = 0;
  uint64_t sum = 0;
  uint32_t th[kHistBins], ts = 0;
  for (Card t = 0; t < kNumCards; ++t) {
    if (used & card_bit(t)) continue;
    c6[5] = t;
    turn_of(c6, th, ts);
    for (int b = 0; b < kHistBins; ++b) hist[b] += th[b];
    sum += ts;
  }
  for (int b = 0; b < kHistBins; ++b) hist[b] /= 2;
  hs_sum = uint32_t(sum / 2);
}
// Cumulative histogram in u16 fixed point (`scale` per count), all 48 bins (the last is the constant total).
void hist_to_cdf(const uint32_t* hist, uint32_t scale, uint16_t* cdf);
// Counts back from such a CDF.
void cdf_to_hist(const uint16_t* cdf, uint32_t scale, uint32_t* hist);

// ---- Brute-force references (direct enumeration with evaluate_hand; slow, for checks).
uint32_t brute_hs2(Hole h, std::span<const Card> board5);
// num / den per cluster against the opponents of each cluster.
void brute_ochs(Hole h, std::span<const Card> board5, std::span<const uint8_t> cluster_of_combo, int clusters,
                uint32_t* num, uint32_t* den);
// Histogram of hs2 bins over all runouts of a 3- or 4-card board (1,081 or 46 runouts).
void brute_hist(Hole h, std::span<const Card> board, uint32_t* hist, uint32_t& hs_sum);

// ---- Full-size passes (the offline pipeline). Progress messages go to `log`.
using Log = std::function<void(const std::string&)>;

// Pass A over the 134,459 canonical river boards (orbit sizes as weights): hs2 and the orbit size of every
// [2,5] class, and the river hand-strength histogram of each preflop class (13x13 grid order,
// hand_classes.hpp) over all C(52,5) boards. Self-checks: every class reached, the same hs2 from every member
// of an orbit, the weights sum to C(52,5) x C(47,2); throws std::runtime_error otherwise.
struct RiverStrength {
  std::vector<uint16_t> hs2;           // [river class]
  std::vector<uint8_t> weight;         // [river class]
  std::vector<uint64_t> preflop_hist;  // [class x 48]
  double seconds = 0;
};
RiverStrength river_strength(ThreadPool* pool, const Log& log = {});

// OCHS opponent clusters: k-means (EMD) over the 169 classes' hand-strength CDFs (u16, 65535 = all boards),
// weighted by the class's combos (4 / 6 / 12).
struct OchsClusters {
  std::array<uint8_t, 169> cluster_of_class{};  // grid order
  std::vector<uint8_t> cluster_of_combo;        // 1,326 entries
  std::vector<uint16_t> centres;                // k x 48
  std::vector<uint16_t> class_cdf;              // 169 x 48 (the clustered points)
  uint32_t k = 0, iterations = 0;
  bool converged = false;
  std::string inertia;
};
OchsClusters ochs_clusters(const std::vector<uint64_t>& preflop_hist, int k, uint64_t seed, ThreadPool* pool);

// Pass B: the OCHS feature of every river class ([class x 8] u16).
std::vector<uint16_t> river_features(const OchsClusters& ochs, ThreadPool* pool, const Log& log = {});

// Histogram features of one street: cdf [class x 48], orbit sizes, and sum of hs2 over the runouts (for the
// bucket statistics: mean equity = hs_sum / (runouts x 1980)).
struct HistFeatures {
  std::vector<uint16_t> cdf;
  std::vector<uint8_t> weight;
  std::vector<uint32_t> hs_sum;
  double seconds = 0;
};
// Orbit size of a hand (hole pair as a set, board as a set) under the 24 suit permutations, by enumeration;
// independent of the indexer whose unindex() multiplicity gives the pipeline's weights (the self-checks).
uint32_t suit_orbit_size(Hole h, std::span<const Card> board);

// Both throw std::runtime_error unless every class got a non-zero orbit size and the sizes sum to the raw
// hand count (kRawTurnHands / kRawFlopHands).
HistFeatures turn_features(const std::vector<uint16_t>& river_hs2, ThreadPool* pool, const Log& log = {});
HistFeatures flop_features(const HistFeatures& turn, ThreadPool* pool, const Log& log = {});

}  // namespace gs::cardabs
