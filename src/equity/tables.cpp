// Equity tables: deal counts, accessors, files, sha256, cache (docs/design/mc2t.md).
#include "gpusolver/equity/tables.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>

#include "gpusolver/combos.hpp"
#include "gpusolver/equity/generate.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::equity {

// ---------------------------------------------------------------------------------------------------------
// Deal counts
// ---------------------------------------------------------------------------------------------------------

std::vector<uint32_t> hu_class_deals() {
  std::vector<uint32_t> d(size_t(kClasses) * kClasses, 0);
  for (int x = 0; x < kNumCombos; ++x)
    for (int y = x + 1; y < kNumCombos; ++y) {
      if (combo_mask(x) & combo_mask(y)) continue;
      const int a = kComboClass[size_t(x)], b = kComboClass[size_t(y)];
      ++d[size_t(a) * kClasses + size_t(b)];
      ++d[size_t(b) * kClasses + size_t(a)];
    }
  return d;
}

std::vector<uint32_t> threeway_class_deals_dense() {
  // For each disjoint combo pair (x, y), the number of class-c combos disjoint from both:
  //   size(c) - sum over the 4 cards z of #(c-combos holding z) + #(c-combos made of two of the 4 cards),
  // the last term because a combo of two of the cards was subtracted twice.
  std::array<std::array<int16_t, 51>, kNumCards> holding{};  // classes of the 51 combos holding a card
  for (int z = 0; z < kNumCards; ++z) {
    int n = 0;
    for (int w = 0; w < kNumCards; ++w)
      if (w != z) holding[size_t(z)][size_t(n++)] = kComboClass[size_t(combo_index(Card(z), Card(w)))];
  }
  std::array<int32_t, kClasses> base{};
  for (int c = 0; c < kClasses; ++c) base[size_t(c)] = hand_class_size(c);
  std::vector<uint32_t> d(size_t(kClasses) * kClasses * kClasses, 0);
  for (int x = 0; x < kNumCombos; ++x)
    for (int y = x + 1; y < kNumCombos; ++y) {
      if (combo_mask(x) & combo_mask(y)) continue;
      const Hole hx = combo_hole(x), hy = combo_hole(y);
      const std::array<Card, 4> cards{hx.c1, hx.c2, hy.c1, hy.c2};
      std::array<int32_t, kClasses> n = base;
      for (Card z : cards)
        for (int16_t c : holding[z]) --n[size_t(c)];
      for (int p = 0; p < 4; ++p)
        for (int q = p + 1; q < 4; ++q) ++n[size_t(kComboClass[size_t(combo_index(cards[p], cards[q]))])];
      const int a = kComboClass[size_t(x)], b = kComboClass[size_t(y)];
      uint32_t* ab = &d[(size_t(a) * kClasses + size_t(b)) * kClasses];
      uint32_t* ba = &d[(size_t(b) * kClasses + size_t(a)) * kClasses];
      for (int c = 0; c < kClasses; ++c) {
        ab[c] += uint32_t(n[size_t(c)]);
        ba[c] += uint32_t(n[size_t(c)]);
      }
    }
  return d;
}

bool class_triple_possible(int a, int b, int c) {
  std::array<int, 13> need{};
  for (int k : {a, b, c}) {
    ++need[size_t(hand_class_hi(k))];
    ++need[size_t(hand_class_lo(k))];
  }
  for (int n : need)
    if (n > 4) return false;
  return true;
}

// ---------------------------------------------------------------------------------------------------------
// Accessors
// ---------------------------------------------------------------------------------------------------------

double HuClassTable::equity(int i, int j) const {
  const uint32_t p = i <= j ? pair_index(i, j) : pair_index(j, i);
  const uint64_t den = 2 * uint64_t(deals[p]) * kBoardsHu;
  const uint64_t num = i <= j ? half_points[p] : den - half_points[p];
  return double(num) / double(den);
}

double HuComboTable::equity(int x, int y) const {
  constexpr uint64_t den = 2 * kBoardsHu;
  if (x < y) return double(half_points[combo_pair_index(x, y)]) / double(den);
  return double(den - half_points[combo_pair_index(y, x)]) / double(den);
}

double ThreewayTable::share(int a, int b, int c) const {
  const uint32_t idx = colex_index(a, b, c);
  const std::array<int, 3> t = colex_triple(idx);
  const int pos = t[0] == a ? 0 : t[1] == a ? 1 : 2;
  return shares[idx][size_t(pos)];
}

double DeadClassTable::equity(int i, int j, int k) const {
  if (!class_triple_possible(i, j, k)) return 0.0;
  if (i == j) return 0.5;
  if (i < j) return e2[size_t(pair_index_strict(i, j)) * kClasses + size_t(k)];
  return 1.0 - e2[size_t(pair_index_strict(j, i)) * kClasses + size_t(k)];
}

// ---------------------------------------------------------------------------------------------------------
// sha256 (FIPS 180-4), for table files
// ---------------------------------------------------------------------------------------------------------

namespace {

class Sha256 {
 public:
  void update(const void* data, size_t n) {
    const auto* p = static_cast<const unsigned char*>(data);
    total_ += n;
    while (n > 0) {
      const size_t take = std::min(n, size_t(64) - fill_);
      std::memcpy(buf_ + fill_, p, take);
      fill_ += take;
      p += take;
      n -= take;
      if (fill_ == 64) {
        block(buf_);
        fill_ = 0;
      }
    }
  }
  std::string hex() {
    const uint64_t bits = total_ * 8;
    const unsigned char pad = 0x80;
    update(&pad, 1);
    const unsigned char zero = 0;
    while (fill_ != 56) update(&zero, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; ++i) len[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
    update(len, 8);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (uint32_t v : h_)
      for (int s = 28; s >= 0; s -= 4) out += kHex[(v >> s) & 15];
    return out;
  }

 private:
  static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void block(const unsigned char* p) {
    static constexpr uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 |
             uint32_t(p[4 * i + 3]);
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
    h_[5] += f;
    h_[6] += g;
    h_[7] += h;
  }
  uint32_t h_[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  unsigned char buf_[64] = {};
  size_t fill_ = 0;
  uint64_t total_ = 0;
};

}  // namespace

std::string sha256_bytes(const void* data, size_t size) {
  Sha256 s;
  s.update(data, size);
  return s.hex();
}

std::string sha256_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + path.string());
  Sha256 s;
  std::vector<char> buf(1 << 20);
  while (in) {
    in.read(buf.data(), std::streamsize(buf.size()));
    s.update(buf.data(), size_t(in.gcount()));
  }
  return s.hex();
}

// ---------------------------------------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------------------------------------

namespace {

constexpr char kMagic[8] = {'G', 'S', 'E', 'Q', 'T', 'B', 'L', '\0'};
constexpr uint32_t kVersion = 1;
static_assert(std::endian::native == std::endian::little, "table files are little-endian");

uint64_t entries_of(TableKind k) {
  switch (k) {
    case TableKind::kHuClass:
      return kClassPairs;
    case TableKind::kHuCombo:
      return kComboPairs;
    case TableKind::kThreeway:
      return kClassTriples;
    case TableKind::kDeadClass:
      return kDeadClassEntries;
  }
  return 0;
}

uint64_t payload_of(TableKind k) {
  switch (k) {
    case TableKind::kHuClass:
      return uint64_t(kClassPairs) * 8;
    case TableKind::kHuCombo:
      return uint64_t(kComboPairs) * 4;
    case TableKind::kThreeway:
      return uint64_t(kClassTriples) * (2 + 24);
    case TableKind::kDeadClass:
      return kDeadClassEntries * 8;
  }
  return 0;
}

struct Chunk {
  const void* data;
  size_t bytes;
};

void write_file(const std::filesystem::path& path, TableKind kind, std::initializer_list<Chunk> chunks) {
  uint64_t payload = 0;
  for (const Chunk& c : chunks) payload += c.bytes;
  if (payload != payload_of(kind))
    throw std::logic_error("equity table: wrong payload size for " + path.string());
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
  // A private temporary name (two processes, or two threads of one, may write the same file at once),
  // renamed into place when complete.
  static std::atomic<uint64_t> serial{0};
  const std::filesystem::path tmp =
      path.string() + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(serial.fetch_add(1));
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + tmp.string());
    const uint32_t version = kVersion, k = uint32_t(kind);
    const uint64_t entries = entries_of(kind);
    out.write(kMagic, 8);
    out.write(reinterpret_cast<const char*>(&version), 4);
    out.write(reinterpret_cast<const char*>(&k), 4);
    out.write(reinterpret_cast<const char*>(&entries), 8);
    out.write(reinterpret_cast<const char*>(&payload), 8);
    for (const Chunk& c : chunks) out.write(static_cast<const char*>(c.data), std::streamsize(c.bytes));
    if (!out) throw std::runtime_error("write failed: " + tmp.string());
  }
  std::filesystem::rename(tmp, path);
}

std::ifstream open_table(const std::filesystem::path& path, TableKind kind) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open equity table " + path.string());
  char magic[8];
  uint32_t version = 0, k = 0;
  uint64_t entries = 0, payload = 0;
  in.read(magic, 8);
  in.read(reinterpret_cast<char*>(&version), 4);
  in.read(reinterpret_cast<char*>(&k), 4);
  in.read(reinterpret_cast<char*>(&entries), 8);
  in.read(reinterpret_cast<char*>(&payload), 8);
  if (!in || std::memcmp(magic, kMagic, 8) != 0 || version != kVersion || k != uint32_t(kind) ||
      entries != entries_of(kind) || payload != payload_of(kind))
    throw std::runtime_error("not a " + std::string(table_file_name(kind)) + " table (version " +
                             std::to_string(kVersion) + "): " + path.string());
  return in;
}

template <class T>
void read_into(std::ifstream& in, std::vector<T>& v, size_t n, const std::filesystem::path& path) {
  v.resize(n);
  in.read(reinterpret_cast<char*>(v.data()), std::streamsize(n * sizeof(T)));
  if (!in) throw std::runtime_error("short equity table: " + path.string());
}

}  // namespace

std::string_view table_file_name(TableKind kind) {
  switch (kind) {
    case TableKind::kHuClass:
      return "hu_class.gseq";
    case TableKind::kHuCombo:
      return "hu_combo.gseq";
    case TableKind::kThreeway:
      return "threeway.gseq";
    case TableKind::kDeadClass:
      return "dead_class.gseq";
  }
  return "";
}

void write_table(const std::filesystem::path& path, const HuClassTable& t) {
  write_file(path, TableKind::kHuClass,
             {{t.deals.data(), t.deals.size() * 4}, {t.half_points.data(), t.half_points.size() * 4}});
}
void write_table(const std::filesystem::path& path, const HuComboTable& t) {
  write_file(path, TableKind::kHuCombo, {{t.half_points.data(), t.half_points.size() * 4}});
}
void write_table(const std::filesystem::path& path, const ThreewayTable& t) {
  write_file(path, TableKind::kThreeway,
             {{t.deals.data(), t.deals.size() * 2}, {t.shares.data(), t.shares.size() * 24}});
}
void write_table(const std::filesystem::path& path, const DeadClassTable& t) {
  write_file(path, TableKind::kDeadClass, {{t.e2.data(), t.e2.size() * 8}});
}

HuClassTable read_hu_class(const std::filesystem::path& path) {
  std::ifstream in = open_table(path, TableKind::kHuClass);
  HuClassTable t;
  read_into(in, t.deals, kClassPairs, path);
  read_into(in, t.half_points, kClassPairs, path);
  return t;
}
HuComboTable read_hu_combo(const std::filesystem::path& path) {
  std::ifstream in = open_table(path, TableKind::kHuCombo);
  HuComboTable t;
  read_into(in, t.half_points, kComboPairs, path);
  return t;
}
ThreewayTable read_threeway(const std::filesystem::path& path) {
  std::ifstream in = open_table(path, TableKind::kThreeway);
  ThreewayTable t;
  read_into(in, t.deals, kClassTriples, path);
  read_into(in, t.shares, kClassTriples, path);
  return t;
}
DeadClassTable read_dead_class(const std::filesystem::path& path) {
  std::ifstream in = open_table(path, TableKind::kDeadClass);
  DeadClassTable t;
  read_into(in, t.e2, size_t(kDeadClassEntries), path);
  return t;
}

// ---------------------------------------------------------------------------------------------------------
// Cache
// ---------------------------------------------------------------------------------------------------------

std::filesystem::path default_cache_dir() {
  if (const char* e = std::getenv("GPUSOLVER_EQUITY_DIR"); e && *e) return std::filesystem::path(e);
  const char* home = std::getenv("HOME");
  const std::filesystem::path h =
      home && *home ? std::filesystem::path(home) : std::filesystem::temp_directory_path();
#if defined(__APPLE__)
  return h / "Library" / "Caches" / "gpusolver" / "equity";
#else
  if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x)
    return std::filesystem::path(x) / "gpusolver" / "equity";
  return h / ".cache" / "gpusolver" / "equity";
#endif
}

namespace {

// An advisory lock on a file of the cache directory (flock), held for the lifetime of the object: a second
// process asking for the same tables waits for the first one's generation instead of repeating it.
class DirLock {
 public:
  explicit DirLock(const std::filesystem::path& file) {
    fd_ = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) throw std::runtime_error("cannot open the cache lock " + file.string());
    while (::flock(fd_, LOCK_EX) != 0) {
      if (errno != EINTR) {
        ::close(fd_);
        throw std::runtime_error("cannot lock " + file.string());
      }
    }
  }
  ~DirLock() { ::close(fd_); }  // closing releases the lock
  DirLock(const DirLock&) = delete;
  DirLock& operator=(const DirLock&) = delete;

 private:
  int fd_ = -1;
};

}  // namespace

std::string threeway_missing_message(const std::filesystem::path& path) {
  return "equity table missing or different: " + path.string() +
         " (the three-way and E2 tables are generated only on request: run `gs_equity_tables generate --tables "
         "threeway --dir " + path.parent_path().string() +
         "`, a few minutes on every core, or set GPUSOLVER_EQUITY_DIR to a directory holding them)";
}

std::filesystem::path ensure_table(TableKind kind, const EnsureOptions& opt) {
  const std::filesystem::path dir = opt.dir.empty() ? default_cache_dir() : opt.dir;
  const std::filesystem::path path = dir / table_file_name(kind);
  const std::string_view want = expected_sha256(kind);
  auto log = [&](const std::string& s) {
    if (opt.log) opt.log(s);
  };
  auto verified = [&](bool report) {
    if (!std::filesystem::exists(path)) return false;
    const std::string got = sha256_file(path);
    if (got == want) return true;
    if (report) log(path.string() + ": sha256 " + got + " differs from the expected " + std::string(want));
    return false;
  };
  if (verified(true)) return path;
  const bool hu = kind == TableKind::kHuClass || kind == TableKind::kHuCombo;
  if (!hu && !opt.generate_threeway) throw std::runtime_error(threeway_missing_message(path));
  if (!opt.generate) throw std::runtime_error("equity table missing or different: " + path.string());

  // One generation per table pair at a time: threads of this process wait on the mutex, other processes on
  // the lock file; whoever comes second finds the verified file and returns it.
  static std::mutex mu_hu, mu_threeway;
  std::lock_guard<std::mutex> guard(hu ? mu_hu : mu_threeway);
  std::filesystem::create_directories(dir);
  const DirLock lock(dir / (hu ? ".lock.hu" : ".lock.threeway"));
  if (verified(false)) return path;

  std::unique_ptr<ThreadPool> own;
  ThreadPool* pool = opt.pool;
  if (!pool) {
    own = std::make_unique<ThreadPool>(ThreadPoolOptions{});
    pool = own.get();
  }
  if (hu) {
    log("generating the heads-up tables into " + dir.string());
    HuTables t = generate_hu(pool);
    if (!t.stats.failures.empty())
      throw std::runtime_error("heads-up generator self-check failed: " + t.stats.failures[0]);
    write_table(dir / table_file_name(TableKind::kHuClass), t.cls);
    write_table(dir / table_file_name(TableKind::kHuCombo), t.combo);
  } else {
    log("generating the three-way tables into " + dir.string() + " (minutes)");
    ThreewayTables t = generate_threeway(pool);
    if (!t.stats.failures.empty())
      throw std::runtime_error("three-way generator self-check failed: " + t.stats.failures[0]);
    write_table(dir / table_file_name(TableKind::kThreeway), t.shares);
    write_table(dir / table_file_name(TableKind::kDeadClass), t.dead);
  }
  const std::string got = sha256_file(path);
  if (got != want)
    throw std::runtime_error("generated " + path.string() + " has sha256 " + got + ", expected " +
                             std::string(want));
  return path;
}

}  // namespace gs::equity
