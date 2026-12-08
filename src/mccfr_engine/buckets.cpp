// Postflop card buckets of a blueprint (MC10): see buckets.hpp.
#include "mccfr_engine/buckets.hpp"

#include <cstdio>
#include <stdexcept>

#include "gpusolver/combos.hpp"

namespace gs::mccfr::nlhe {

namespace {
constexpr const char* kSyntheticPrefix = "synthetic:mod:";

void set_indexers(std::array<const RoundIndexer*, 3>& ix) {
  for (int s = 0; s < 3; ++s) ix[size_t(s)] = &hand_indexer(3 + s);
}
}  // namespace

Bucketing::Bucketing(std::shared_ptr<const cardabs::Abstraction> abs) : abs_(std::move(abs)) {
  if (!abs_ || abs_->empty()) throw std::invalid_argument("Bucketing: an empty abstraction");
  set_indexers(indexer_);
  for (int s = 0; s < 3; ++s) {
    const auto st = cardabs::kStreets[size_t(s)];
    if (abs_->num_classes(st) != indexer_[size_t(s)]->total_classes())
      throw std::invalid_argument("Bucketing: the abstraction is not full size");
    table_[size_t(s)] = abs_->table(st).data();
    counts_[size_t(s)] = abs_->num_buckets(st);
  }
  fingerprint_ = abs_->fingerprint();
}

Bucketing Bucketing::synthetic(std::array<uint32_t, 3> buckets) {
  for (uint32_t b : buckets)
    if (b < 1 || b > 65535) throw std::invalid_argument("synthetic buckets: 1 to 65,535 per street");
  Bucketing r;
  set_indexers(r.indexer_);
  r.counts_ = buckets;
  r.fingerprint_ = synthetic_fingerprint(buckets);
  return r;
}

std::string Bucketing::synthetic_fingerprint(std::array<uint32_t, 3> b) {
  return std::string(kSyntheticPrefix) + std::to_string(b[0]) + "," + std::to_string(b[1]) + "," +
         std::to_string(b[2]);
}

bool Bucketing::parse_synthetic(const std::string& fp, std::array<uint32_t, 3>& out) {
  if (fp.rfind(kSyntheticPrefix, 0) != 0) return false;
  unsigned a = 0, b = 0, c = 0;
  char tail = 0;
  if (std::sscanf(fp.c_str() + std::char_traits<char>::length(kSyntheticPrefix), "%u,%u,%u%c", &a, &b, &c, &tail) != 3)
    return false;
  if (synthetic_fingerprint({a, b, c}) != fp) return false;  // canonical text only
  out = {a, b, c};
  return true;
}

Bucketing Bucketing::load(const std::string& fingerprint, const std::string& file_hint,
                          const std::filesystem::path& dir) {
  std::array<uint32_t, 3> syn{};
  if (parse_synthetic(fingerprint, syn)) return synthetic(syn);
  const std::string want = cardabs::normalize_fingerprint(fingerprint);
  if (!file_hint.empty() && std::filesystem::is_regular_file(file_hint)) {
    auto a = std::make_shared<cardabs::Abstraction>(cardabs::Abstraction::read_file(file_hint));
    if (a->fingerprint() != want)
      throw cardabs::FormatError("gs.abs: " + file_hint + " holds " + a->fingerprint() + ", not " + want);
    return Bucketing(std::move(a));
  }
  std::filesystem::path d = dir;
  if (d.empty() && !file_hint.empty()) {
    const std::filesystem::path h(file_hint);
    if (std::filesystem::is_directory(h)) d = h;
  }
  const std::filesystem::path p = cardabs::cache_path(want, d);
  if (!std::filesystem::exists(p)) {
    const std::filesystem::path q = cardabs::cache_path(want);
    if (d.empty() || !std::filesystem::exists(q))
      throw std::runtime_error("abstraction file not found: " + want + " (looked for " + p.string() +
                               (d.empty() ? "" : " and " + q.string()) +
                               "; engine option abstraction.file_hint or GPUSOLVER_ABS_DIR)");
    return Bucketing(std::make_shared<cardabs::Abstraction>(cardabs::Abstraction::load(want)));
  }
  return Bucketing(std::make_shared<cardabs::Abstraction>(cardabs::Abstraction::load(want, d)));
}

std::string Bucketing::file_name() const { return abs_ ? abs_->file_name() : std::string(); }

void Bucketing::board_buckets(std::span<const Card> board, std::span<uint16_t> out) const {
  const size_t n = board.size();
  if (n < 3 || n > 5) throw std::invalid_argument("board_buckets: board of 3 to 5 cards");
  if (out.size() < size_t(kNumCombos)) throw std::invalid_argument("board_buckets: 1326 outputs");
  if (abs_) {
    abs_->board_buckets(board, out);
    return;
  }
  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  for (int ci = 0; ci < kNumCombos; ++ci) {
    const Hole h = combo_hole(ci);
    if ((card_bit(h.c1) | card_bit(h.c2)) & bm) {
      out[size_t(ci)] = cardabs::kNoBucket;
      continue;
    }
    out[size_t(ci)] = bucket(int(n) - 3, h, board.data());
  }
}

}  // namespace gs::mccfr::nlhe
