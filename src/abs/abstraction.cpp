// Bucket tables, lookups and the gs.abs/1 file (include/gpusolver/abs/abstraction.hpp;
// docs/design/gsabs_format.md).
#include "gpusolver/abs/abstraction.hpp"

#include <fcntl.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>

#include "gpusolver/abs/features.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_indexer.hpp"

static_assert(std::endian::native == std::endian::little,
              "gs.abs/1 is written in host order: little-endian only");

namespace gs::cardabs {

namespace {

using json = nlohmann::json;  // std::map objects: dump() sorts keys, no whitespace = canonical JSON

constexpr size_t kAlign = 64;
constexpr size_t kPreamble = 18;
constexpr uint64_t kMaxHeader = uint64_t(64) << 20;
constexpr uint64_t kChunkEntries = uint64_t(1) << 19;  // 1 MiB of u16 per chunk
constexpr size_t kChunkHead = 32, kChunkRecord = 32;
constexpr int kZstdLevel = 3;

const std::array<uint64_t, 3> kFullClasses = {kFlopClasses, kTurnClasses, kRiverClasses};

size_t pad_to(size_t n) { return (n + kAlign - 1) / kAlign * kAlign; }

template <class T>
void put(std::string& s, T v) {
  char b[sizeof(T)];
  std::memcpy(b, &v, sizeof(T));
  s.append(b, sizeof(T));
}
template <class T>
T get(std::string_view s, size_t off) {
  if (off + sizeof(T) > s.size()) throw FormatError("gs.abs: truncated section");
  T v;
  std::memcpy(&v, s.data() + off, sizeof(T));
  return v;
}

std::string encode_table(const std::vector<uint16_t>& t) {
  const uint64_t n = t.size();
  const uint64_t chunks = (n + kChunkEntries - 1) / kChunkEntries;
  std::string head;
  put<uint32_t>(head, 2);
  put<uint32_t>(head, uint32_t(chunks));
  put<uint64_t>(head, n);
  put<uint64_t>(head, kChunkEntries);
  put<uint64_t>(head, 0);
  std::string data;
  std::vector<std::array<uint64_t, 3>> rec;  // offset, stored, raw (+ codec)
  std::vector<uint8_t> codec;
  std::vector<char> buf(ZSTD_compressBound(kChunkEntries * 2));
  const uint64_t data_start = kChunkHead + chunks * kChunkRecord;
  for (uint64_t c = 0; c < chunks; ++c) {
    const uint64_t b = c * kChunkEntries, e = std::min(n, b + kChunkEntries);
    const char* raw = reinterpret_cast<const char*>(t.data() + b);
    const size_t raw_len = size_t(e - b) * 2;
    const size_t z = ZSTD_compress(buf.data(), buf.size(), raw, raw_len, kZstdLevel);
    const bool use_z = !ZSTD_isError(z) && z < raw_len;
    rec.push_back({data_start + data.size(), use_z ? z : raw_len, raw_len});
    codec.push_back(use_z ? 1 : 0);
    if (use_z)
      data.append(buf.data(), z);
    else
      data.append(raw, raw_len);
  }
  std::string out = head;
  for (size_t c = 0; c < rec.size(); ++c) {
    put<uint64_t>(out, rec[c][0]);
    put<uint64_t>(out, rec[c][1]);
    put<uint64_t>(out, rec[c][2]);
    put<uint8_t>(out, codec[c]);
    out.append(7, '\0');
  }
  out += data;
  return out;
}

// `expected` = the identity's class count, already checked against the indexer's (so at most 123,156,254):
// nothing is allocated from an unchecked size.
std::vector<uint16_t> decode_table(std::string_view s, uint64_t expected) {
  if (s.size() < kChunkHead) throw FormatError("gs.abs: bucket section too short");
  if (get<uint32_t>(s, 0) != 2) throw FormatError("gs.abs: bucket entries must be u16");
  const uint32_t chunks = get<uint32_t>(s, 4);
  const uint64_t n = get<uint64_t>(s, 8);
  const uint64_t per = get<uint64_t>(s, 16);
  if (n != expected) throw FormatError("gs.abs: bucket section size differs from the header");
  if (per == 0 || per > (uint64_t(1) << 26) || (n + per - 1) / per != chunks)
    throw FormatError("gs.abs: bad chunk layout");
  if (kChunkHead + uint64_t(chunks) * kChunkRecord > s.size())
    throw FormatError("gs.abs: truncated chunk table");
  std::vector<uint16_t> t(n);
  for (uint32_t c = 0; c < chunks; ++c) {
    const size_t r = kChunkHead + size_t(c) * kChunkRecord;
    const uint64_t off = get<uint64_t>(s, r), stored = get<uint64_t>(s, r + 8),
                   raw = get<uint64_t>(s, r + 16);
    const uint8_t codec = get<uint8_t>(s, r + 24);
    const uint64_t b = uint64_t(c) * per, e = std::min(n, b + per);
    if (raw != (e - b) * 2 || off > s.size() || stored > s.size() - off)
      throw FormatError("gs.abs: bad chunk");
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

std::string encode_centroids(const AbstractionParts::StreetPart& p) {
  std::string s;
  put<uint32_t>(s, p.buckets);
  put<uint32_t>(s, p.centroid_dim);
  s.append(reinterpret_cast<const char*>(p.centroids.data()), p.centroids.size() * 2);
  return s;
}

std::string encode_stats(const AbstractionParts::StreetPart& p) {
  std::string s;
  put<uint32_t>(s, p.buckets);
  put<uint32_t>(s, p.hs_denominator);
  for (const BucketStat& b : p.stats) {
    put<uint64_t>(s, b.mass);
    put<uint64_t>(s, b.hs_sum);
  }
  return s;
}

json parse_object(const std::string& text, const char* what) {
  json j = json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object())
    throw std::invalid_argument(std::string("gs.abs: ") + what + " is not a JSON object");
  return j;
}

json identity_of(const AbstractionParts& p, const std::array<std::string, 3>& sha) {
  json id;
  id["schema"] = kSchema;
  id["indexer"] = {{"name", "waugh2013"},
                   {"cards", "4*rank+suit; own hole cards as round 0, the board as one set"},
                   {"streets", {{"flop", "[2,3]"}, {"turn", "[2,4]"}, {"river", "[2,5]"}}}};
  json st = json::object();
  for (const Street s : kStreets) {
    const auto& sp = p.streets[size_t(slot(s))];
    st[street_name(s)] = {
        {"buckets", sp.buckets}, {"classes", sp.table.size()}, {"table_sha256", sha[size_t(slot(s))]}};
  }
  id["streets"] = st;
  return id;
}

struct Section {
  std::string name, codec;
  std::string bytes;
};

}  // namespace

const char* street_name(Street s) {
  switch (s) {
    case Street::kFlop:
      return "flop";
    case Street::kTurn:
      return "turn";
    case Street::kRiver:
      return "river";
  }
  return "?";
}

std::string sha256_hex(const void* data, size_t size) { return gs::equity::sha256_bytes(data, size); }

Abstraction::Abstraction(AbstractionParts parts) : parts_(std::move(parts)) { finalize(parts_.full_size); }

void Abstraction::finalize(bool check_full, const std::array<std::string, 3>* known_sha) {
  for (const Street s : kStreets) {
    const auto& sp = parts_.streets[size_t(slot(s))];
    const std::string nm = street_name(s);
    if (sp.buckets < 1 || sp.buckets > 65535) throw std::invalid_argument("gs.abs: " + nm + " bucket count");
    if (sp.table.size() > kFullClasses[size_t(slot(s))])
      throw std::invalid_argument("gs.abs: " + nm + " table larger than the indexer");
    if (sp.centroid_dim != (s == Street::kRiver ? uint32_t(kOchsClusters) : uint32_t(kHistBins)))
      throw std::invalid_argument("gs.abs: " + nm + " centroid dimension (flop / turn 48, river 8)");
    if (check_full && sp.table.size() != kFullClasses[size_t(slot(s))])
      throw std::invalid_argument("gs.abs: " + nm + " table has " + std::to_string(sp.table.size()) +
                                  " entries, the indexer " + std::to_string(kFullClasses[size_t(slot(s))]));
    if (sp.centroids.size() != size_t(sp.buckets) * sp.centroid_dim)
      throw std::invalid_argument("gs.abs: " + nm + " centroids size");
    if (sp.stats.size() != sp.buckets) throw std::invalid_argument("gs.abs: " + nm + " stats size");
    if (sp.hs_denominator == 0) throw std::invalid_argument("gs.abs: " + nm + " hs denominator");
    const uint16_t mx = sp.table.empty() ? 0 : *std::max_element(sp.table.begin(), sp.table.end());
    if (!sp.table.empty() && mx >= sp.buckets)
      throw std::invalid_argument("gs.abs: " + nm + " bucket id out of range");
  }
  if (parts_.ochs_k != uint32_t(kOchsClusters)) throw std::invalid_argument("gs.abs: OCHS needs 8 clusters");
  if (parts_.ochs_centres.size() != size_t(parts_.ochs_k) * kHistBins)
    throw std::invalid_argument("gs.abs: OCHS centres size");
  for (const uint8_t c : parts_.ochs_cluster_of_class)
    if (c >= parts_.ochs_k) throw std::invalid_argument("gs.abs: OCHS cluster id out of range");
  for (const Street s : kStreets) {
    const auto& t = parts_.streets[size_t(slot(s))].table;
    table_sha_[size_t(slot(s))] =
        known_sha ? (*known_sha)[size_t(slot(s))] : sha256_hex(t.data(), t.size() * 2);
  }
  identity_json_ = identity_of(parts_, table_sha_).dump();
  fingerprint_ = "sha256:" + sha256_hex(identity_json_.data(), identity_json_.size());
}

std::string Abstraction::fingerprint_hex() const {
  return fingerprint_.size() > 7 ? fingerprint_.substr(7) : fingerprint_;
}

std::string Abstraction::to_bytes(std::string* header_out) const {
  if (empty()) throw std::logic_error("gs.abs: empty abstraction");
  std::vector<Section> secs;
  for (const Street s : kStreets)
    secs.push_back({std::string("buckets/") + street_name(s), "chunked",
                    encode_table(parts_.streets[size_t(slot(s))].table)});
  for (const Street s : kStreets)
    secs.push_back({std::string("centroids/") + street_name(s), "raw",
                    encode_centroids(parts_.streets[size_t(slot(s))])});
  for (const Street s : kStreets)
    secs.push_back(
        {std::string("stats/") + street_name(s), "raw", encode_stats(parts_.streets[size_t(slot(s))])});
  {
    json o;
    o["k"] = parts_.ochs_k;
    o["cluster_of_class"] =
        std::vector<int>(parts_.ochs_cluster_of_class.begin(), parts_.ochs_cluster_of_class.end());
    o["centres"] = parts_.ochs_centres;
    secs.push_back({"ochs", "json", o.dump()});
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
  for (const Street s : kStreets) {
    const auto& sp = parts_.streets[size_t(slot(s))];
    streets[street_name(s)] = {{"centroid_dim", sp.centroid_dim},
                               {"hs_denominator", sp.hs_denominator},
                               {"nonempty_buckets", nonempty_buckets(s)}};
  }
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

void Abstraction::write_file(const std::filesystem::path& path) const {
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

Abstraction Abstraction::load(std::string_view fingerprint, const std::filesystem::path& dir,
                              const ReadOptions& opt) {
  const std::string want = normalize_fingerprint(fingerprint);
  const std::filesystem::path p = cache_path(want, dir);
  if (!std::filesystem::exists(p))
    throw std::runtime_error("abstraction " + want + " not found: " + p.string());
  Abstraction a = read_file(p, opt);
  if (a.fingerprint() != want)
    throw FormatError("gs.abs: " + p.string() + " holds " + a.fingerprint() + ", not " + want);
  return a;
}

Abstraction Abstraction::read_file(const std::filesystem::path& path, const ReadOptions& opt) {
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

Abstraction Abstraction::from_bytes(std::string_view b, const ReadOptions& opt) {
  if (b.size() < kPreamble || std::memcmp(b.data(), kMagic, 6) != 0)
    throw FormatError("not a gs.abs file (magic)");
  const uint32_t version = get<uint32_t>(b, 6);
  if (version != kVersion)
    throw FormatError("gs.abs version " + std::to_string(version) + " is not supported");
  const uint64_t hlen = get<uint64_t>(b, 10);
  if (hlen > kMaxHeader || kPreamble + hlen > b.size()) throw FormatError("gs.abs: bad header length");
  const std::string htext(b.substr(kPreamble, size_t(hlen)));
  const json h = json::parse(htext, nullptr, false);
  if (h.is_discarded() || !h.is_object()) throw FormatError("gs.abs: header is not JSON");
  if (h.value("schema", "") != kSchema) throw FormatError("gs.abs: schema is not gs.abs/1");
  const size_t data_start = pad_to(kPreamble + size_t(hlen));
  std::map<std::string, std::string_view> sec;
  try {
    // PL9: a merged-index (Omaha) file is OmahaAbstraction's (omaha_abstraction.hpp).
    if (h.contains("identity") && h.at("identity").is_object() && h.at("identity").contains("indexer") &&
        h.at("identity").at("indexer").is_object() && h.at("identity").at("indexer").value("name", "") == "merged")
      throw FormatError("gs.abs: an Omaha (merged-index) abstraction; read it with gs::cardabs::OmahaAbstraction");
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
    AbstractionParts p;
    p.full_size = opt.require_full_size;
    const json& id = h.at("identity");
    for (const Street s : kStreets) {
      auto& sp = p.streets[size_t(slot(s))];
      const std::string nm = street_name(s);
      sp.buckets = id.at("streets").at(nm).at("buckets").get<uint32_t>();
      if (sp.buckets < 1 || sp.buckets > 65535) throw FormatError("gs.abs: " + nm + " bucket count");
      const uint64_t classes = id.at("streets").at(nm).at("classes").get<uint64_t>();
      const uint64_t full = kFullClasses[size_t(slot(s))];
      if (classes > full || (opt.require_full_size && classes != full))
        throw FormatError("gs.abs: " + nm + " has " + std::to_string(classes) + " classes, the indexer " +
                          std::to_string(full));
      sp.table = decode_table(need("buckets/" + nm), classes);
      const std::string_view c = need("centroids/" + nm);
      if (get<uint32_t>(c, 0) != sp.buckets) throw FormatError("gs.abs: centroids/" + nm + " bucket count");
      sp.centroid_dim = get<uint32_t>(c, 4);
      if (sp.centroid_dim != (s == Street::kRiver ? uint32_t(kOchsClusters) : uint32_t(kHistBins)))
        throw FormatError("gs.abs: centroids/" + nm + " dimension");
      if (c.size() != 8 + size_t(sp.buckets) * sp.centroid_dim * 2)
        throw FormatError("gs.abs: centroids/" + nm + " size");
      sp.centroids.resize(size_t(sp.buckets) * sp.centroid_dim);
      std::memcpy(sp.centroids.data(), c.data() + 8, sp.centroids.size() * 2);
      const std::string_view st = need("stats/" + nm);
      if (get<uint32_t>(st, 0) != sp.buckets || st.size() != 8 + size_t(sp.buckets) * 16)
        throw FormatError("gs.abs: stats/" + nm + " size");
      sp.hs_denominator = get<uint32_t>(st, 4);
      sp.stats.resize(sp.buckets);
      for (uint32_t k = 0; k < sp.buckets; ++k)
        sp.stats[k] = {get<uint64_t>(st, 8 + size_t(k) * 16), get<uint64_t>(st, 16 + size_t(k) * 16)};
    }
    const json o = json::parse(need("ochs"));
    p.ochs_k = o.at("k").get<uint32_t>();
    if (p.ochs_k != uint32_t(kOchsClusters)) throw FormatError("gs.abs: ochs k must be 8");
    const auto cls = o.at("cluster_of_class").get<std::vector<int>>();
    if (cls.size() != 169) throw FormatError("gs.abs: ochs cluster_of_class size");
    for (size_t i = 0; i < 169; ++i) {
      if (cls[i] < 0 || uint32_t(cls[i]) >= p.ochs_k)
        throw FormatError("gs.abs: ochs cluster id out of range");
      p.ochs_cluster_of_class[i] = uint8_t(cls[i]);
    }
    p.ochs_centres = o.at("centres").get<std::vector<uint16_t>>();
    p.features_json = h.at("features").dump();
    p.clustering_json = h.at("clustering").dump();
    p.checks_json = h.at("checks").dump();
    if (h.contains("provenance")) p.provenance_json = h.at("provenance").dump();
    Abstraction a;
    a.parts_ = std::move(p);
    try {
      // Without verification the table hashes are taken from the header (no 277 MB of sha256).
      std::array<std::string, 3> claimed;
      for (const Street s : kStreets)
        claimed[size_t(slot(s))] = id.at("streets").at(street_name(s)).at("table_sha256").get<std::string>();
      a.finalize(opt.require_full_size, opt.verify ? nullptr : &claimed);
    } catch (const std::invalid_argument& e) {
      throw FormatError(e.what());
    }
    // finalize() hashed the decoded tables; the identity must match what the header claims.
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

AbstractionSummary read_summary(const std::filesystem::path& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + path.string());
  f.seekg(0, std::ios::end);
  const uint64_t size = uint64_t(f.tellg());
  f.seekg(0);
  std::string pre(kPreamble, '\0');
  if (size < kPreamble || !f.read(pre.data(), std::streamsize(kPreamble)) || std::memcmp(pre.data(), kMagic, 6) != 0)
    throw FormatError("not a gs.abs file (magic)");
  const uint32_t version = get<uint32_t>(pre, 6);
  if (version != kVersion) throw FormatError("gs.abs version " + std::to_string(version) + " is not supported");
  const uint64_t hlen = get<uint64_t>(pre, 10);
  if (hlen > kMaxHeader || kPreamble + hlen > size) throw FormatError("gs.abs: bad header length");
  std::string htext(size_t(hlen), '\0');
  if (!f.read(htext.data(), std::streamsize(hlen))) throw std::runtime_error("read failed: " + path.string());
  const json h = json::parse(htext, nullptr, false);
  if (h.is_discarded() || !h.is_object()) throw FormatError("gs.abs: header is not JSON");
  if (h.value("schema", "") != kSchema) throw FormatError("gs.abs: schema is not gs.abs/1");
  AbstractionSummary s;
  s.file_bytes = size;
  try {
    const uint64_t data_start = pad_to(kPreamble + size_t(hlen));
    for (const json& sec : h.at("sections")) {
      const uint64_t off = sec.at("offset").get<uint64_t>(), len = sec.at("length").get<uint64_t>();
      if (off % kAlign != 0 || data_start + off > size || len > size - data_start - off)
        throw FormatError("gs.abs: section " + sec.at("name").get<std::string>() + " out of bounds (truncated file?)");
    }
    const json& id = h.at("identity");
    const std::string idj = id.dump();
    s.fingerprint = h.at("fingerprint").get<std::string>();
    if ("sha256:" + sha256_hex(idj.data(), idj.size()) != s.fingerprint)
      throw FormatError("gs.abs: fingerprint differs from the identity");
    const json* cl = h.contains("clustering") && h["clustering"].is_object() ? &h["clustering"] : nullptr;
    for (const Street st : kStreets) {
      const size_t i = size_t(slot(st));
      const json& js = id.at("streets").at(street_name(st));
      s.buckets[i] = js.at("buckets").get<uint32_t>();
      s.classes[i] = js.at("classes").get<uint64_t>();
      if (cl && cl->contains(street_name(st)) && (*cl)[street_name(st)].is_object()) {
        const json& c = (*cl)[street_name(st)];
        if (c.contains("max_iters") && c["max_iters"].is_number_unsigned()) s.max_iters[i] = c["max_iters"].get<uint32_t>();
        if (c.contains("iterations") && c["iterations"].is_number_unsigned())
          s.iterations[i] = c["iterations"].get<uint32_t>();
      }
    }
    if (cl && cl->contains("preset") && (*cl)["preset"].is_string()) s.preset = (*cl)["preset"].get<std::string>();
    if (cl && cl->contains("seed") && (*cl)["seed"].is_string()) s.seed = (*cl)["seed"].get<std::string>();
    if (h.contains("provenance") && h["provenance"].is_object() && h["provenance"].contains("created") &&
        h["provenance"]["created"].is_string())
      s.created = h["provenance"]["created"].get<std::string>();
  } catch (const json::exception& e) {
    throw FormatError(std::string("gs.abs: malformed header: ") + e.what());
  }
  return s;
}

uint16_t Abstraction::bucket(Hole h, std::span<const Card> board) const {
  const size_t n = board.size();
  if (n < 3 || n > 5) throw std::invalid_argument("bucket: board of 3 to 5 cards");
  if (!parts_.full_size) throw std::logic_error("bucket: not a full-size abstraction");
  Card c[7] = {h.c1, h.c2};
  for (size_t i = 0; i < n; ++i) c[2 + i] = board[i];
  const uint64_t idx = hand_indexer(int(n)).index(std::span<const Card>(c, n + 2));
  return parts_.streets[n - 3].table[idx];
}

std::array<uint16_t, 3> Abstraction::street_buckets(Hole h, std::span<const Card> board5) const {
  if (board5.size() != 5) throw std::invalid_argument("street_buckets: 5 board cards");
  return {bucket(h, board5.first(3)), bucket(h, board5.first(4)), bucket(h, board5)};
}

void Abstraction::board_buckets(std::span<const Card> board, std::span<uint16_t> out) const {
  const size_t n = board.size();
  if (n < 3 || n > 5) throw std::invalid_argument("board_buckets: board of 3 to 5 cards");
  if (out.size() < size_t(kNumCombos)) throw std::invalid_argument("board_buckets: 1326 outputs");
  if (!parts_.full_size) throw std::logic_error("board_buckets: not a full-size abstraction");
  const RoundIndexer& ix = hand_indexer(int(n));
  const auto& t = parts_.streets[n - 3].table;
  CardMask bm = 0;
  Card c[7];
  for (size_t i = 0; i < n; ++i) {
    bm |= card_bit(board[i]);
    c[2 + i] = board[i];
  }
  for (int ci = 0; ci < kNumCombos; ++ci) {
    const Hole hc = combo_hole(ci);
    const Card c1 = hc.c1, c2 = hc.c2;
    if ((card_bit(c1) | card_bit(c2)) & bm) {
      out[size_t(ci)] = kNoBucket;
      continue;
    }
    c[0] = c1;
    c[1] = c2;
    out[size_t(ci)] = t[ix.index(std::span<const Card>(c, n + 2))];
  }
}

double Abstraction::mean_equity(Street s, uint32_t bucket) const {
  const auto& sp = parts_.streets[size_t(slot(s))];
  const BucketStat& b = sp.stats.at(bucket);
  if (b.mass == 0) return 0.0;
  return double(b.hs_sum) / (double(b.mass) * double(sp.hs_denominator));
}

uint32_t Abstraction::nonempty_buckets(Street s) const {
  uint32_t n = 0;
  for (const BucketStat& b : parts_.streets[size_t(slot(s))].stats) n += b.mass != 0;
  return n;
}

// ---------------------------------------------------------------------------------------------------------

std::filesystem::path default_cache_dir() {
  if (const char* e = std::getenv("GPUSOLVER_ABS_DIR"); e && *e) return std::filesystem::path(e);
  const char* home = std::getenv("HOME");
  const std::filesystem::path h =
      home && *home ? std::filesystem::path(home) : std::filesystem::temp_directory_path();
#if defined(__APPLE__)
  return h / "Library" / "Caches" / "gpusolver" / "abstractions";
#else
  if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x)
    return std::filesystem::path(x) / "gpusolver" / "abstractions";
  return h / ".cache" / "gpusolver" / "abstractions";
#endif
}

std::string normalize_fingerprint(std::string_view fingerprint) {
  std::string_view hex = fingerprint;
  if (hex.substr(0, 7) == "sha256:") hex.remove_prefix(7);
  const bool ok = hex.size() == 64 && std::all_of(hex.begin(), hex.end(), [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                  });
  if (!ok) throw std::invalid_argument("not an abstraction fingerprint: " + std::string(fingerprint));
  return "sha256:" + std::string(hex);
}

std::filesystem::path cache_path(std::string_view fingerprint, const std::filesystem::path& dir) {
  std::string_view hex = fingerprint;
  if (hex.substr(0, 7) == "sha256:") hex.remove_prefix(7);
  return (dir.empty() ? default_cache_dir() : dir) / (std::string(hex) + kFileExtension);
}

std::filesystem::path build_marker_path(std::string_view preset, const std::filesystem::path& dir) {
  return (dir.empty() ? default_cache_dir() : dir) / (std::string(preset) + kFileExtension + "-building");
}

const std::vector<FlopClass>& canonical_flops() {
  static const std::vector<FlopClass> flops = [] {
    const RoundIndexer& ix = flop_indexer();
    std::vector<FlopClass> v(ix.total_classes());
    for (uint64_t i = 0; i < ix.total_classes(); ++i) {
      const CanonicalResult r = ix.unindex(i);
      v[i].cards = {r.canonical[0], r.canonical[1], r.canonical[2]};
      v[i].multiplicity = uint8_t(r.multiplicity);
    }
    return v;
  }();
  return flops;
}

CanonicalFlop canonical_flop(std::span<const Card> flop3) {
  if (flop3.size() != 3) throw std::invalid_argument("canonical_flop: 3 cards");
  const CanonicalResult r = flop_indexer().canonicalize(flop3);
  return {uint16_t(r.index), r.suit_perm};
}

}  // namespace gs::cardabs
