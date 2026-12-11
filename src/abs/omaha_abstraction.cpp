// The Omaha card abstraction: merged-index bucket tables, lookups and the gs.abs/1 file
// (include/gpusolver/abs/omaha_abstraction.hpp; docs/design/pl9.md §5-§6).
#include "gpusolver/abs/omaha_abstraction.hpp"

#include <fcntl.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>

#include "gpusolver/hand_indexer.hpp"

namespace gs::cardabs {

namespace {

using json = nlohmann::json;

// gs.abs/1 framing (gsabs_format.md §2, §4): the hold'em file's preamble, 64-byte alignment and `chunked` u16
// codec. abstraction.cpp keeps its own copy, unchanged, so the hold'em writer stays byte for byte what it was.
constexpr size_t kAlign = 64;
constexpr size_t kPreamble = 18;
constexpr uint64_t kMaxHeader = uint64_t(64) << 20;
constexpr uint64_t kChunkEntries = uint64_t(1) << 19;  // 1 MiB of u16 per chunk
constexpr size_t kChunkHead = 32, kChunkRecord = 32;
constexpr int kZstdLevel = 3;

size_t pad_to(size_t n) { return (n + kAlign - 1) / kAlign * kAlign; }

template <class T>
void put(std::string& s, T v) {
  char b[sizeof(T)];
  std::memcpy(b, &v, sizeof(T));
  s.append(b, sizeof(T));
}
template <class T>
T get(std::string_view s, size_t off) {
  if (off > s.size() || sizeof(T) > s.size() - off) throw FormatError("gs.abs: truncated section");
  T v;
  std::memcpy(&v, s.data() + off, sizeof(T));
  return v;
}

std::string encode_table(const std::vector<uint16_t>& t) {
  const uint64_t n = t.size();
  const uint64_t chunks = (n + kChunkEntries - 1) / kChunkEntries;
  std::string out;
  put<uint32_t>(out, 2);
  put<uint32_t>(out, uint32_t(chunks));
  put<uint64_t>(out, n);
  put<uint64_t>(out, kChunkEntries);
  put<uint64_t>(out, 0);
  const uint64_t data_start = kChunkHead + chunks * kChunkRecord;
  out.resize(data_start, '\0');
  std::vector<char> buf(ZSTD_compressBound(kChunkEntries * 2));
  for (uint64_t c = 0; c < chunks; ++c) {
    const uint64_t b = c * kChunkEntries, e = std::min(n, b + kChunkEntries);
    const char* raw = reinterpret_cast<const char*>(t.data() + b);
    const size_t raw_len = size_t(e - b) * 2;
    const size_t z = ZSTD_compress(buf.data(), buf.size(), raw, raw_len, kZstdLevel);
    const bool use_z = !ZSTD_isError(z) && z < raw_len;
    std::string rec;
    put<uint64_t>(rec, out.size());
    put<uint64_t>(rec, use_z ? z : raw_len);
    put<uint64_t>(rec, raw_len);
    put<uint8_t>(rec, use_z ? 1 : 0);
    rec.append(7, '\0');
    std::memcpy(out.data() + kChunkHead + c * kChunkRecord, rec.data(), kChunkRecord);
    if (use_z)
      out.append(buf.data(), z);
    else
      out.append(raw, raw_len);
  }
  return out;
}

// `expected` is the entry count the header promises, already checked against the indexer (nothing is allocated
// from an unchecked size).
std::vector<uint16_t> decode_table(std::string_view s, uint64_t expected) {
  if (s.size() < kChunkHead) throw FormatError("gs.abs: bucket section too short");
  if (get<uint32_t>(s, 0) != 2) throw FormatError("gs.abs: bucket entries must be u16");
  const uint32_t chunks = get<uint32_t>(s, 4);
  const uint64_t n = get<uint64_t>(s, 8);
  const uint64_t per = get<uint64_t>(s, 16);
  if (n != expected) throw FormatError("gs.abs: bucket section size differs from the header");
  if (per == 0 || per > (uint64_t(1) << 26) || (n + per - 1) / per != chunks)
    throw FormatError("gs.abs: bad chunk layout");
  if (kChunkHead + uint64_t(chunks) * kChunkRecord > s.size()) throw FormatError("gs.abs: truncated chunk table");
  std::vector<uint16_t> t(n);
  for (uint32_t c = 0; c < chunks; ++c) {
    const size_t r = kChunkHead + size_t(c) * kChunkRecord;
    const uint64_t off = get<uint64_t>(s, r), stored = get<uint64_t>(s, r + 8), raw = get<uint64_t>(s, r + 16);
    const uint8_t codec = get<uint8_t>(s, r + 24);
    const uint64_t b = uint64_t(c) * per, e = std::min(n, b + per);
    if (raw != (e - b) * 2 || off > s.size() || stored > s.size() - off) throw FormatError("gs.abs: bad chunk");
    char* dst = reinterpret_cast<char*>(t.data() + b);
    if (codec == 0) {
      if (stored != raw) throw FormatError("gs.abs: bad raw chunk");
      std::memcpy(dst, s.data() + off, raw);
    } else if (codec == 1) {
      const size_t got = ZSTD_decompress(dst, raw, s.data() + off, stored);
      if (ZSTD_isError(got) || got != raw) throw FormatError("gs.abs: zstd chunk does not decode");
    } else {
      throw FormatError("gs.abs: unknown chunk codec");
    }
  }
  return t;
}

constexpr int board_cards_of(Street s) { return int(s) + 2; }

json parse_object(const std::string& text, const char* what) {
  json j = json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object())
    throw std::invalid_argument(std::string("gs.abs: ") + what + " is not a JSON object");
  return j;
}

uint64_t rows_of(const OmahaStreetPart& p, uint64_t covered) {
  return p.board_local ? covered * p.buckets_per_board : p.buckets;
}

std::string encode_coverage(const OmahaStreetPart& p) {
  std::string s;
  put<uint32_t>(s, p.all_boards ? 0 : 1);
  put<uint32_t>(s, 0);
  put<uint64_t>(s, p.coverage.size());
  for (const uint64_t b : p.coverage) put<uint64_t>(s, b);
  return s;
}

std::string encode_centroids(const OmahaStreetPart& p, uint64_t rows) {
  std::string s;
  put<uint32_t>(s, uint32_t(rows));
  put<uint32_t>(s, p.dim);
  s.append(reinterpret_cast<const char*>(p.centroids.data()), p.centroids.size() * 2);
  return s;
}

std::string encode_cells(const OmahaStreetPart& p) {
  std::string s;
  put<uint32_t>(s, uint32_t(p.cells.size() / kOmahaCells));
  put<uint32_t>(s, kOmahaCells);
  for (const auto& c : p.cells) {
    put<uint32_t>(s, c[0]);
    put<uint32_t>(s, c[1]);
  }
  return s;
}

std::string encode_stats(const OmahaStreetPart& p) {
  std::string s;
  put<uint32_t>(s, uint32_t(p.stats.size()));
  put<uint32_t>(s, 65535);
  for (const OmahaBucketStat& b : p.stats) {
    put<uint64_t>(s, b.mass);
    put<uint64_t>(s, b.eq_sum);
  }
  return s;
}

struct Section {
  std::string name, codec, bytes;
};

}  // namespace

const char* omaha_variant_name(int hole_cards) {
  switch (hole_cards) {
    case 4:
      return "plo4";
    case 5:
      return "plo5";
    case 6:
      return "plo6";
  }
  return "?";
}

std::string gsabs_indexer_name(std::string_view header_json) {
  const json h = json::parse(header_json, nullptr, false);
  if (h.is_discarded() || !h.is_object() || !h.contains("identity") || !h["identity"].is_object()) return "";
  const json& id = h["identity"];
  if (!id.contains("indexer") || !id["indexer"].is_object() || !id["indexer"].contains("name") ||
      !id["indexer"]["name"].is_string())
    return "";
  return id["indexer"]["name"].get<std::string>();
}

OmahaAbstraction::OmahaAbstraction(OmahaAbstractionParts parts) : parts_(std::move(parts)) {
  for (const Street s : kStreets) {
    OmahaStreetPart& p = parts_.streets[size_t(slot(s))];
    if (p.board_local) {
      if (p.buckets_per_board < 1 || p.buckets_per_board > 65535)
        throw std::invalid_argument("gs.abs: board-local buckets per board must be 1..65535");
      const uint64_t total = board_indexer(board_cards_of(s)).total_classes() * uint64_t(p.buckets_per_board);
      if (total > 0xFFFFFFFFull) throw std::invalid_argument("gs.abs: too many board-local bucket ids");
      p.buckets = uint32_t(total);
    }
  }
  finalize(true);
}

void OmahaAbstraction::finalize(bool verify, const std::array<std::string, 3>* known_sha) {
  const int k = parts_.hole_cards;
  if (k < 4 || k > 6) throw std::invalid_argument("gs.abs: Omaha hole cards must be 4..6");
  json id;
  id["schema"] = kSchema;
  id["indexer"] = {{"name", "merged"},
                   {"id_space", std::string(MergedIndexer::id_space())},
                   {"numbering_version", kMergedNumberingVersion},
                   {"variant", omaha_variant_name(k)},
                   {"hole_cards", k},
                   {"live_rule", "suit live iff board count >= n - 2"},
                   {"boards", "waugh2013 {n}"}};
  json st = json::object();
  for (const Street s : kStreets) {
    const size_t si = size_t(slot(s));
    const OmahaStreetPart& p = parts_.streets[si];
    const std::string nm = street_name(s);
    const int n = board_cards_of(s);
    const MergedIndexer& mi = merged_indexer(k, n);
    const uint64_t nb = mi.board_classes();
    if (p.board_local) {
      if (p.buckets_per_board < 1 || p.buckets_per_board > 65535 ||
          uint64_t(p.buckets) != nb * uint64_t(p.buckets_per_board))
        throw std::invalid_argument("gs.abs: " + nm + " board-local bucket counts");
    } else if (p.buckets < 1 || p.buckets > 65535 || p.buckets_per_board != 0) {
      throw std::invalid_argument("gs.abs: " + nm + " bucket count must be 1..65535");
    }
    uint64_t covered = nb, expected = 0;
    std::vector<uint64_t>& off = slice_off_[si];
    off.clear();
    if (p.all_boards) {
      if (!p.coverage.empty()) throw std::invalid_argument("gs.abs: " + nm + " coverage list with all boards");
      expected = mi.total_classes();
    } else {
      if (p.coverage.empty()) throw std::invalid_argument("gs.abs: " + nm + " empty coverage");
      covered = p.coverage.size();
      off.reserve(covered + 1);
      off.push_back(0);
      for (size_t i = 0; i < p.coverage.size(); ++i) {
        if (p.coverage[i] >= nb || (i > 0 && p.coverage[i] <= p.coverage[i - 1]))
          throw std::invalid_argument("gs.abs: " + nm + " coverage must be ascending board classes");
        expected += mi.classes_on_board(p.coverage[i]);
        off.push_back(expected);
      }
    }
    if (p.table.size() != expected)
      throw std::invalid_argument("gs.abs: " + nm + " table has " + std::to_string(p.table.size()) +
                                  " entries, the coverage " + std::to_string(expected));
    const uint32_t bound = p.board_local ? p.buckets_per_board : p.buckets;
    if (verify && !p.table.empty() && *std::max_element(p.table.begin(), p.table.end()) >= bound)
      throw std::invalid_argument("gs.abs: " + nm + " bucket id out of range");
    const uint64_t rows = rows_of(p, covered);
    if (p.dim == 0 || p.dim > 1024 || p.centroids.size() != rows * p.dim)
      throw std::invalid_argument("gs.abs: " + nm + " centroids size");
    if (p.stats.size() != rows) throw std::invalid_argument("gs.abs: " + nm + " stats size");
    if (p.cells.size() != (p.board_local ? covered : 1) * kOmahaCells)
      throw std::invalid_argument("gs.abs: " + nm + " cells size");
    table_sha_[si] = known_sha ? (*known_sha)[si] : sha256_hex(p.table.data(), p.table.size() * 2);
    coverage_sha_[si] =
        p.all_boards ? "all" : "sha256:" + sha256_hex(p.coverage.data(), p.coverage.size() * sizeof(uint64_t));
    st[nm] = {{"board_cards", n},
              {"scope", p.board_local ? "board" : "global"},
              {"buckets_per_board", p.buckets_per_board},
              {"buckets", p.buckets},
              {"classes", p.table.size()},
              {"board_classes", covered},
              {"coverage", coverage_sha_[si]},
              {"table_sha256", table_sha_[si]}};
  }
  id["streets"] = st;
  identity_json_ = id.dump();
  fingerprint_ = "sha256:" + sha256_hex(identity_json_.data(), identity_json_.size());
}

uint64_t OmahaAbstraction::covered_boards(Street s) const {
  const OmahaStreetPart& p = part(s);
  return p.all_boards ? merged_indexer(parts_.hole_cards, board_cards_of(s)).board_classes() : p.coverage.size();
}

int64_t OmahaAbstraction::coverage_position(Street s, uint64_t board_class) const {
  const OmahaStreetPart& p = part(s);
  if (p.all_boards)
    return board_class < merged_indexer(parts_.hole_cards, board_cards_of(s)).board_classes() ? int64_t(board_class)
                                                                                                : -1;
  const auto it = std::lower_bound(p.coverage.begin(), p.coverage.end(), board_class);
  if (it == p.coverage.end() || *it != board_class) return -1;
  return int64_t(it - p.coverage.begin());
}

bool OmahaAbstraction::covers(std::span<const Card> board) const {
  if (board.size() < 3 || board.size() > 5) throw std::invalid_argument("covers: board of 3 to 5 cards");
  const Street s = Street(board.size() - 2);
  return coverage_position(s, board_indexer(int(board.size())).index(board)) >= 0;
}

OmahaBoard OmahaAbstraction::prepare(std::span<const Card> board) const {
  if (empty()) throw std::logic_error("OmahaAbstraction: empty");
  if (board.size() < 3 || board.size() > 5) throw std::invalid_argument("prepare: board of 3 to 5 cards");
  const Street s = Street(board.size() - 2);
  const size_t si = size_t(slot(s));
  const OmahaStreetPart& p = parts_.streets[si];
  OmahaBoard b;
  b.street = s;
  b.merged = merged_indexer(parts_.hole_cards, int(board.size())).prepare(board);
  const uint64_t bc = b.merged.board_class();
  uint64_t pos, start;
  if (p.all_boards) {
    pos = bc;
    start = b.merged.offset();
  } else {
    const int64_t q = coverage_position(s, bc);
    if (q < 0)
      throw std::out_of_range(std::string("OmahaAbstraction: ") + street_name(s) + " board class " +
                              std::to_string(bc) + " is not covered");
    pos = uint64_t(q);
    start = slice_off_[si][pos];
  }
  b.slice = p.table.data() + start;
  b.base = p.board_local ? uint32_t(bc * p.buckets_per_board) : 0;
  b.stat_row = p.board_local ? pos * p.buckets_per_board : 0;
  return b;
}

uint32_t OmahaAbstraction::bucket(std::span<const Card> hole, std::span<const Card> board) const {
  const auto h = make_hole_cards(hole);
  if (!h || int(h->k) != parts_.hole_cards) throw std::invalid_argument("bucket: hole cards");
  return bucket(prepare(board), *h);
}

std::array<uint32_t, 3> OmahaAbstraction::street_buckets(std::span<const Card> hole,
                                                         std::span<const Card> board5) const {
  if (board5.size() != 5) throw std::invalid_argument("street_buckets: 5 board cards");
  const auto h = make_hole_cards(hole);
  if (!h || int(h->k) != parts_.hole_cards) throw std::invalid_argument("street_buckets: hole cards");
  return {bucket(prepare(board5.first(3)), *h), bucket(prepare(board5.first(4)), *h), bucket(prepare(board5), *h)};
}

OmahaDeal OmahaAbstraction::prepare_deal(std::span<const Card> board5) const {
  if (board5.size() != 5) throw std::invalid_argument("prepare_deal: 5 board cards");
  return {{prepare(board5.first(3)), prepare(board5.first(4)), prepare(board5)}};
}

void OmahaAbstraction::board_buckets(std::span<const Card> board, std::span<uint32_t> out) const {
  board_buckets(prepare(board), out);
}

void OmahaAbstraction::board_buckets(const OmahaBoard& b, std::span<uint32_t> out) const {
  b.merged.rank_live(out);  // checks out.size()
  const uint16_t* t = b.slice;
  const uint32_t base = b.base;
  for (uint32_t& v : out) v = base + t[v];
}

uint32_t OmahaAbstraction::dense_bucket(Street s, uint32_t bucket) const {
  const OmahaStreetPart& p = part(s);
  if (bucket >= p.buckets) throw std::out_of_range("dense_bucket: bucket id out of range");
  if (!p.board_local) return bucket;
  const int64_t pos = coverage_position(s, bucket / p.buckets_per_board);
  if (pos < 0) throw std::out_of_range("dense_bucket: board not covered");
  return uint32_t(uint64_t(pos) * p.buckets_per_board + bucket % p.buckets_per_board);
}

const OmahaBucketStat& OmahaAbstraction::bucket_stat(Street s, uint32_t bucket) const {
  const OmahaStreetPart& p = part(s);
  if (!p.board_local) return p.stats.at(bucket);
  const uint64_t bc = bucket / p.buckets_per_board;
  const int64_t pos = coverage_position(s, bc);
  if (pos < 0) throw std::out_of_range("bucket_stat: board not covered");
  return p.stats.at(uint64_t(pos) * p.buckets_per_board + bucket % p.buckets_per_board);
}

double OmahaAbstraction::mean_equity(Street s, uint32_t bucket) const {
  const OmahaBucketStat& b = bucket_stat(s, bucket);
  return b.mass == 0 ? 0.0 : double(b.eq_sum) / (double(b.mass) * 65535.0);
}

uint32_t OmahaAbstraction::nonempty_buckets(Street s) const {
  uint32_t n = 0;
  for (const OmahaBucketStat& b : part(s).stats) n += b.mass != 0;
  return n;
}

// ---------------------------------------------------------------------------------------------------------
// File

std::string OmahaAbstraction::to_bytes(std::string* header_out) const {
  if (empty()) throw std::logic_error("gs.abs: empty abstraction");
  std::vector<Section> secs;
  for (const Street s : kStreets) {
    const OmahaStreetPart& p = part(s);
    const std::string nm = street_name(s);
    const uint64_t rows = p.stats.size();
    secs.push_back({"coverage/" + nm, "raw", encode_coverage(p)});
    secs.push_back({"buckets/" + nm, "chunked", encode_table(p.table)});
    secs.push_back({"centroids/" + nm, "raw", encode_centroids(p, rows)});
    secs.push_back({"cells/" + nm, "raw", encode_cells(p)});
    secs.push_back({"stats/" + nm, "raw", encode_stats(p)});
  }
  json h;
  h["schema"] = kSchema;
  h["fingerprint"] = fingerprint_;
  h["identity"] = json::parse(identity_json_);
  h["features"] = parse_object(parts_.features_json, "features");
  h["clustering"] = parse_object(parts_.clustering_json, "clustering");
  h["checks"] = parse_object(parts_.checks_json, "checks");
  if (!parts_.provenance_json.empty()) h["provenance"] = parse_object(parts_.provenance_json, "provenance");
  json streets = json::object();
  for (const Street s : kStreets)
    streets[street_name(s)] = {{"dim", part(s).dim},
                               {"metric", part(s).dim == 8 ? "l2" : "emd_l1"},
                               {"nonempty_buckets", nonempty_buckets(s)}};
  h["streets"] = streets;
  json arr = json::array();
  size_t off = 0;
  for (const Section& s : secs) {
    arr.push_back({{"name", s.name},
                   {"offset", off},
                   {"length", s.bytes.size()},
                   {"codec", s.codec},
                   {"sha256", sha256_hex(s.bytes.data(), s.bytes.size())}});
    off = pad_to(off + s.bytes.size());
  }
  h["sections"] = arr;
  const std::string header = h.dump();
  std::string out(kMagic, 6);
  put<uint32_t>(out, kVersion);
  put<uint64_t>(out, header.size());
  out += header;
  out.resize(pad_to(out.size()), '\0');
  const size_t data_start = out.size();
  for (const Section& s : secs) {
    out.resize(data_start + pad_to(out.size() - data_start), '\0');
    out += s.bytes;
  }
  if (header_out) *header_out = header;
  return out;
}

void OmahaAbstraction::write_file(const std::filesystem::path& path) const {
  const std::string bytes = to_bytes();
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
  const std::filesystem::path tmp = path.string() + ".tmp-" + std::to_string(::getpid());
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) throw std::runtime_error("cannot write " + tmp.string() + ": " + std::strerror(errno));
  auto fail = [&](const char* what) {
    const int e = errno;
    ::close(fd);
    ::unlink(tmp.c_str());
    throw std::runtime_error(std::string(what) + " failed: " + tmp.string() + ": " + std::strerror(e));
  };
  for (size_t off = 0; off < bytes.size();) {
    const ssize_t w = ::write(fd, bytes.data() + off, std::min<size_t>(bytes.size() - off, size_t(1) << 30));
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) fail("write");
    off += size_t(w);
  }
  if (::fsync(fd) != 0) fail("fsync");
  if (::close(fd) != 0) {
    const int e = errno;
    ::unlink(tmp.c_str());
    throw std::runtime_error("close failed: " + tmp.string() + ": " + std::strerror(e));
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    ::unlink(tmp.c_str());
    throw std::runtime_error("cannot rename " + tmp.string() + " to " + path.string() + ": " + ec.message());
  }
}

OmahaAbstraction OmahaAbstraction::load(std::string_view fingerprint, const std::filesystem::path& dir,
                                        const ReadOptions& opt) {
  const std::string want = normalize_fingerprint(fingerprint);
  const std::filesystem::path p = cache_path(want, dir);
  if (!std::filesystem::exists(p)) throw std::runtime_error("abstraction " + want + " not found: " + p.string());
  OmahaAbstraction a = read_file(p, opt);
  if (a.fingerprint() != want)
    throw FormatError("gs.abs: " + p.string() + " holds " + a.fingerprint() + ", not " + want);
  return a;
}

OmahaAbstraction OmahaAbstraction::read_file(const std::filesystem::path& path, const ReadOptions& opt) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + path.string());
  f.seekg(0, std::ios::end);
  const auto size = f.tellg();
  f.seekg(0);
  std::string bytes(size_t(size), '\0');
  f.read(bytes.data(), size);
  if (!f) throw std::runtime_error("read failed: " + path.string());
  return from_bytes(bytes, opt);
}

std::string OmahaAbstraction::read_header_json(const std::filesystem::path& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + path.string());
  std::string pre(kPreamble, '\0');
  f.read(pre.data(), std::streamsize(kPreamble));
  if (!f || std::memcmp(pre.data(), kMagic, 6) != 0) throw FormatError("not a gs.abs file (magic)");
  const uint32_t version = get<uint32_t>(pre, 6);
  if (version != kVersion) throw FormatError("gs.abs version " + std::to_string(version) + " is not supported");
  const uint64_t hlen = get<uint64_t>(pre, 10);
  if (hlen > kMaxHeader) throw FormatError("gs.abs: bad header length");
  std::string htext(size_t(hlen), '\0');
  f.read(htext.data(), std::streamsize(hlen));
  if (!f) throw FormatError("gs.abs: bad header length");
  const json h = json::parse(htext, nullptr, false);
  if (h.is_discarded() || !h.is_object()) throw FormatError("gs.abs: header is not JSON");
  if (h.value("schema", "") != kSchema) throw FormatError("gs.abs: schema is not gs.abs/1");
  const std::string name = gsabs_indexer_name(htext);
  if (name != "merged")
    throw FormatError("gs.abs: a hold'em (" + (name.empty() ? std::string("waugh2013") : name) +
                      ") abstraction; read it with gs::cardabs::Abstraction");
  return htext;
}

OmahaAbstraction OmahaAbstraction::from_bytes(std::string_view b, const ReadOptions& opt) {
  if (b.size() < kPreamble || std::memcmp(b.data(), kMagic, 6) != 0) throw FormatError("not a gs.abs file (magic)");
  const uint32_t version = get<uint32_t>(b, 6);
  if (version != kVersion) throw FormatError("gs.abs version " + std::to_string(version) + " is not supported");
  const uint64_t hlen = get<uint64_t>(b, 10);
  if (hlen > kMaxHeader || kPreamble + hlen > b.size()) throw FormatError("gs.abs: bad header length");
  const std::string htext(b.substr(kPreamble, size_t(hlen)));
  const json h = json::parse(htext, nullptr, false);
  if (h.is_discarded() || !h.is_object()) throw FormatError("gs.abs: header is not JSON");
  if (h.value("schema", "") != kSchema) throw FormatError("gs.abs: schema is not gs.abs/1");
  const size_t data_start = pad_to(kPreamble + size_t(hlen));
  try {
    const json& id = h.at("identity");
    const json& ix = id.at("indexer");
    const std::string name = ix.at("name").get<std::string>();
    if (name != "merged")
      throw FormatError("gs.abs: a hold'em (" + name + ") abstraction; read it with gs::cardabs::Abstraction");
    if (ix.at("id_space").get<std::string>() != MergedIndexer::id_space())
      throw FormatError("gs.abs: unknown id space");
    if (ix.at("numbering_version").get<uint32_t>() != kMergedNumberingVersion)
      throw FormatError("gs.abs: merged numbering version " + ix.at("numbering_version").dump() +
                        " is not supported (this reader knows version 1)");
    const int k = ix.at("hole_cards").get<int>();
    if (k < 4 || k > 6) throw FormatError("gs.abs: Omaha hole cards must be 4..6");
    std::map<std::string, std::string_view> sec;
    for (const json& s : h.at("sections")) {
      const uint64_t off = s.at("offset").get<uint64_t>(), len = s.at("length").get<uint64_t>();
      if (off % kAlign != 0 || data_start + off > b.size() || len > b.size() - data_start - off)
        throw FormatError("gs.abs: section " + s.at("name").get<std::string>() + " out of bounds");
      const std::string_view bytes = b.substr(data_start + size_t(off), size_t(len));
      if (opt.verify && sha256_hex(bytes.data(), bytes.size()) != s.at("sha256").get<std::string>())
        throw FormatError("gs.abs: section " + s.at("name").get<std::string>() + " fails its sha256");
      sec[s.at("name").get<std::string>()] = bytes;
    }
    auto need = [&](const std::string& n) {
      auto it = sec.find(n);
      if (it == sec.end()) throw FormatError("gs.abs: missing section " + n);
      return it->second;
    };
    OmahaAbstractionParts p;
    p.hole_cards = k;
    std::array<std::string, 3> claimed;
    for (const Street s : kStreets) {
      OmahaStreetPart& sp = p.streets[size_t(slot(s))];
      const std::string nm = street_name(s);
      const json& js = id.at("streets").at(nm);
      const int n = board_cards_of(s);
      if (js.at("board_cards").get<int>() != n) throw FormatError("gs.abs: " + nm + " board cards");
      const std::string scope = js.at("scope").get<std::string>();
      if (scope != "board" && scope != "global") throw FormatError("gs.abs: " + nm + " scope");
      sp.board_local = scope == "board";
      sp.buckets_per_board = js.at("buckets_per_board").get<uint32_t>();
      sp.buckets = js.at("buckets").get<uint32_t>();
      const MergedIndexer& mi = merged_indexer(k, n);
      const uint64_t nb = mi.board_classes();
      if (sp.board_local ? (sp.buckets_per_board < 1 || sp.buckets_per_board > 65535 ||
                            uint64_t(sp.buckets) != nb * sp.buckets_per_board)
                         : (sp.buckets < 1 || sp.buckets > 65535 || sp.buckets_per_board != 0))
        throw FormatError("gs.abs: " + nm + " bucket count");
      // Coverage first: it fixes the table size, checked before anything is allocated from the file.
      const std::string_view cv = need("coverage/" + nm);
      const uint32_t mode = get<uint32_t>(cv, 0);
      const uint64_t count = get<uint64_t>(cv, 8);
      if (mode > 1 || (mode == 0 && count != 0) || (mode == 1 && (count == 0 || count > nb)) ||
          cv.size() != 16 + count * 8)
        throw FormatError("gs.abs: coverage/" + nm + " malformed");
      sp.all_boards = mode == 0;
      uint64_t expected = sp.all_boards ? mi.total_classes() : 0;
      sp.coverage.resize(count);
      for (uint64_t i = 0; i < count; ++i) {
        sp.coverage[i] = get<uint64_t>(cv, 16 + i * 8);
        if (sp.coverage[i] >= nb || (i > 0 && sp.coverage[i] <= sp.coverage[i - 1]))
          throw FormatError("gs.abs: coverage/" + nm + " not ascending board classes");
        expected += mi.classes_on_board(sp.coverage[i]);
      }
      const uint64_t covered = sp.all_boards ? nb : count;
      if (js.at("classes").get<uint64_t>() != expected || js.at("board_classes").get<uint64_t>() != covered)
        throw FormatError("gs.abs: " + nm + " class count differs from its coverage");
      sp.table = decode_table(need("buckets/" + nm), expected);
      const uint32_t bound = sp.board_local ? sp.buckets_per_board : sp.buckets;
      for (const uint16_t v : sp.table)
        if (v >= bound) throw FormatError("gs.abs: " + nm + " bucket id out of range");
      const uint64_t rows = rows_of(sp, covered);
      const std::string_view c = need("centroids/" + nm);
      sp.dim = get<uint32_t>(c, 4);
      if (get<uint32_t>(c, 0) != rows || sp.dim == 0 || sp.dim > 1024 || c.size() != 8 + rows * sp.dim * 2)
        throw FormatError("gs.abs: centroids/" + nm + " size");
      sp.centroids.resize(rows * sp.dim);
      std::memcpy(sp.centroids.data(), c.data() + 8, sp.centroids.size() * 2);
      const std::string_view ce = need("cells/" + nm);
      const uint64_t groups = sp.board_local ? covered : 1;
      if (get<uint32_t>(ce, 0) != groups || get<uint32_t>(ce, 4) != uint32_t(kOmahaCells) ||
          ce.size() != 8 + groups * kOmahaCells * 8)
        throw FormatError("gs.abs: cells/" + nm + " size");
      sp.cells.resize(groups * kOmahaCells);
      for (size_t i = 0; i < sp.cells.size(); ++i)
        sp.cells[i] = {get<uint32_t>(ce, 8 + i * 8), get<uint32_t>(ce, 12 + i * 8)};
      const std::string_view sts = need("stats/" + nm);
      if (get<uint32_t>(sts, 0) != rows || sts.size() != 8 + rows * 16)
        throw FormatError("gs.abs: stats/" + nm + " size");
      sp.stats.resize(rows);
      for (uint64_t r = 0; r < rows; ++r)
        sp.stats[r] = {get<uint64_t>(sts, 8 + r * 16), get<uint64_t>(sts, 16 + r * 16)};
      claimed[size_t(slot(s))] = js.at("table_sha256").get<std::string>();
    }
    p.features_json = h.at("features").dump();
    p.clustering_json = h.at("clustering").dump();
    p.checks_json = h.at("checks").dump();
    if (h.contains("provenance")) p.provenance_json = h.at("provenance").dump();
    OmahaAbstraction a;
    a.parts_ = std::move(p);
    try {
      a.finalize(false, opt.verify ? nullptr : &claimed);
    } catch (const std::invalid_argument& e) {
      throw FormatError(e.what());
    }
    if (opt.verify && a.identity_json_ != id.dump())
      throw FormatError("gs.abs: bucket tables do not match the header identity (sha256)");
    if (a.fingerprint_ != h.at("fingerprint").get<std::string>())
      throw FormatError("gs.abs: fingerprint differs from the identity");
    a.header_json_ = htext;
    return a;
  } catch (const json::exception& e) {
    throw FormatError(std::string("gs.abs: malformed header: ") + e.what());
  }
}

}  // namespace gs::cardabs
