#include "gsol/gsol.hpp"

#include <fcntl.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>

#include "gpusolver/combos.hpp"
#include "gpusolver/platform.hpp"

namespace gs::solfile {

static_assert(std::endian::native == std::endian::little, "gs.sol assumes a little-endian host");

namespace {

// CRC-32 slicing-by-8 tables (t[0] is the classic byte table).
struct Crc32Tables {
  uint32_t t[8][256];
  Crc32Tables() {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; ++i)
      for (int s = 1; s < 8; ++s) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
  }
};
const Crc32Tables& crc_tables() {
  static const Crc32Tables tables;
  return tables;
}

void put(std::string& b, const void* p, size_t n) { b.append(static_cast<const char*>(p), n); }
template <class T>
void put_le(std::string& b, T v) {
  char tmp[sizeof(T)];
  std::memcpy(tmp, &v, sizeof(T));
  put(b, tmp, sizeof(T));
}
template <class T>
T get_le(const std::string& b, size_t off) {
  if (off > b.size() || sizeof(T) > b.size() - off) throw FormatError("gs.sol: read past the end of a section");
  T v;
  std::memcpy(&v, b.data() + off, sizeof(T));
  return v;
}
void pad_to(std::string& b, size_t align) {
  while (b.size() % align) b.push_back('\0');
}

const char* street_key(Street s) { return s == Street::kFlop ? "flop" : s == Street::kTurn ? "turn" : "river"; }

std::vector<uint32_t> decision_nodes(const ActionTree& t, Street street) {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < t.size(); ++i)
    if (t.node(i).kind == NodeKind::kDecision && t.node(i).street == street) out.push_back(i);
  return out;
}

CardMask instance_mask(const TreeLayout& L, Street street, int b) {
  const BoardInstance& bi = L.board(street, b);
  CardMask m = 0;
  for (int i = 0; i < bi.num_cards; ++i) m |= card_bit(bi.cards[size_t(i)]);
  return m;
}

}  // namespace

uint64_t fnv1a64(const void* p, size_t n) {
  const unsigned char* c = static_cast<const unsigned char*>(p);
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= c[i];
    h *= 0x100000001b3ull;
  }
  return h;
}
std::string hex64(uint64_t v) {
  char s[17];
  for (int i = 15; i >= 0; --i, v >>= 4) s[i] = "0123456789abcdef"[v & 15];
  s[16] = 0;
  return s;
}
std::string fingerprint(const std::string& bytes) { return "fnv1a64:" + hex64(fnv1a64(bytes.data(), bytes.size())); }

void quantize_u16(const float* p, size_t stride, int k, uint16_t* q) {
  constexpr uint32_t kUnits = 65535;
  if (k < 1 || k > 256) throw std::invalid_argument("quantize_u16: 1..256 actions");
  double x[256], sum = 0;
  for (int a = 0; a < k; ++a) sum += (x[a] = std::clamp(double(p[size_t(a) * stride]), 0.0, 1.0));
  uint32_t total = 0;
  for (int a = 0; a < k; ++a) {
    x[a] = sum > 0 ? x[a] / sum * kUnits : double(kUnits) / k;
    q[a] = uint16_t(std::min<double>(std::floor(x[a]), kUnits));
    total += q[a];
  }
  for (uint32_t r = total; r < kUnits; ++r) {  // remaining units (< k): largest fraction first, ties to lower index
    int best = -1;
    double best_frac = -1;
    for (int a = 0; a < k; ++a) {
      const double frac = x[a] - q[a];
      if (frac > best_frac) best = a, best_frac = frac;
    }
    ++q[best];
    x[best] = q[best];
  }
}

void quantize_u8(const float* p, size_t stride, int k, uint8_t* q) {
  constexpr uint32_t kUnits = 255;
  if (k < 1 || k > 256) throw std::invalid_argument("quantize_u8: 1..256 actions");
  double x[256], sum = 0;
  for (int a = 0; a < k; ++a) {
    const double v = double(p[size_t(a) * stride]);
    sum += (x[a] = std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 0.0);
  }
  uint32_t total = 0;
  for (int a = 0; a < k; ++a) {
    x[a] = sum > 0 ? x[a] / sum * kUnits : double(kUnits) / k;
    q[a] = uint8_t(std::min<double>(std::floor(x[a]), kUnits));
    total += q[a];
  }
  for (uint32_t r = total; r < kUnits; ++r) {  // remaining units (< k): largest fraction first, ties to lower index
    int best = -1;
    double best_frac = -1;
    for (int a = 0; a < k; ++a) {
      const double frac = x[a] - q[a];
      if (frac > best_frac) best = a, best_frac = frac;
    }
    ++q[best];
    x[best] = q[best];
  }
}

// ---------------------------------------------------------------------------------------------------------
// Sections
// ---------------------------------------------------------------------------------------------------------
std::string tree_section(const ActionTree& tree) {
  std::string b;
  b.reserve(4 + tree.size() * kTreeRecordBytes);
  put_le<uint32_t>(b, uint32_t(tree.size()));
  const int pot0 = tree.config().starting_pot;
  std::vector<uint8_t> child_index(tree.size(), 0xFF);
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const auto ch = tree.children(i);
    for (size_t a = 0; a < ch.size(); ++a) child_index[ch[a]] = uint8_t(a);
  }
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    put_le<uint32_t>(b, n.parent < 0 ? 0xFFFFFFFFu : uint32_t(n.parent));
    put_le<uint8_t>(b, uint8_t(n.kind));
    put_le<uint8_t>(b, uint8_t(street_index(n.street) + 1));
    put_le<uint8_t>(b, n.kind == NodeKind::kDecision || n.kind == NodeKind::kFold ? n.player : uint8_t(0xFF));
    put_le<uint8_t>(b, uint8_t(n.action.kind));
    put_le<uint8_t>(b, n.num_children);
    put_le<uint8_t>(b, uint8_t(n.runout ? 1 : 0));
    put_le<uint8_t>(b, child_index[i]);
    put_le<uint8_t>(b, 0);
    put_le<int32_t>(b, n.action.amount);
    put_le<int32_t>(b, n.commit[0]);
    put_le<int32_t>(b, n.commit[1]);
    put_le<int32_t>(b, pot0 + n.commit[0] + n.commit[1]);
    put_le<uint32_t>(b, 0);
  }
  return b;
}

namespace {

const char* source_kind_name(SizeSourceKind k) {
  switch (k) {
    case SizeSourceKind::kConfigBet: return "config_bet";
    case SizeSourceKind::kConfigRaise: return "config_raise";
    case SizeSourceKind::kConfigDonk: return "config_donk";
    case SizeSourceKind::kAfterRaiseBet: return "after_raise_bet";
    case SizeSourceKind::kAfterRaiseRaise: return "after_raise_raise";
    case SizeSourceKind::kAddAllIn: return "add_allin";
    case SizeSourceKind::kAddAllInSpr: return "add_allin_spr";
    case SizeSourceKind::kAllInThreshold: return "allin_threshold";
    case SizeSourceKind::kForceAllInSpr: return "force_allin_spr";
    case SizeSourceKind::kRaiseCapAllIn: return "raise_cap_allin";
    case SizeSourceKind::kEditAddSize: return "edit_add_size";
    case SizeSourceKind::kEditReplaceSizes: return "edit_replace_sizes";
  }
  return "config_bet";
}

bool parse_source_kind(const std::string& s, SizeSourceKind& out) {
  if (s == "config_bet") { out = SizeSourceKind::kConfigBet; return true; }
  if (s == "config_raise") { out = SizeSourceKind::kConfigRaise; return true; }
  if (s == "config_donk") { out = SizeSourceKind::kConfigDonk; return true; }
  if (s == "after_raise_bet") { out = SizeSourceKind::kAfterRaiseBet; return true; }
  if (s == "after_raise_raise") { out = SizeSourceKind::kAfterRaiseRaise; return true; }
  if (s == "add_allin") { out = SizeSourceKind::kAddAllIn; return true; }
  if (s == "add_allin_spr") { out = SizeSourceKind::kAddAllInSpr; return true; }
  if (s == "allin_threshold") { out = SizeSourceKind::kAllInThreshold; return true; }
  if (s == "force_allin_spr") { out = SizeSourceKind::kForceAllInSpr; return true; }
  if (s == "raise_cap_allin") { out = SizeSourceKind::kRaiseCapAllIn; return true; }
  if (s == "edit_add_size") { out = SizeSourceKind::kEditAddSize; return true; }
  if (s == "edit_replace_sizes") { out = SizeSourceKind::kEditReplaceSizes; return true; }
  return false;
}

bool parse_prov_street(const std::string& s, Street& out) {
  if (s == "flop") { out = Street::kFlop; return true; }
  if (s == "turn") { out = Street::kTurn; return true; }
  if (s == "river") { out = Street::kRiver; return true; }
  return false;
}

void append_json_string(std::string& o, const std::string& s) {
  o.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\b': o += "\\b"; break;
      case '\f': o += "\\f"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          o += buf;
        } else {
          o.push_back(char(c));
        }
    }
  }
  o.push_back('"');
}

}  // namespace

std::string tree_provenance_section(const ActionTree& tree) {
  if (!tree.has_provenance()) return {};
  const auto& pool = tree.provenance_pool();
  const auto& ids = tree.node_provenance_ids();
  std::string o;
  o.reserve(64 + pool.size() * 96 + ids.size() * 4);
  o += "{\"nodes\":[";
  for (size_t i = 0; i < ids.size(); ++i) {
    if (i) o.push_back(',');
    if (ids[i] == ActionTree::kNoProvenance)
      o += "-1";
    else
      o += std::to_string(ids[i]);
  }
  o += "],\"pool\":[";
  char numbuf[32];
  for (size_t pi = 0; pi < pool.size(); ++pi) {
    if (pi) o.push_back(',');
    const ActionProvenance& ap = pool[pi];
    o.push_back('{');
    bool first = true;
    if (ap.merging_threshold > 0) {
      std::snprintf(numbuf, sizeof numbuf, "%.17g", ap.merging_threshold);
      o += "\"merging_threshold\":";
      o += numbuf;
      first = false;
    }
    if (!first) o.push_back(',');
    o += "\"sources\":[";
    for (size_t si = 0; si < ap.sources.size(); ++si) {
      if (si) o.push_back(',');
      const SizeSource& s = ap.sources[si];
      o.push_back('{');
      bool sf = true;
      auto sep = [&] {
        if (!sf) o.push_back(',');
        sf = false;
      };
      if (s.clamped_min) {
        sep();
        o += "\"clamped_min\":true";
      }
      if (s.edit_index >= 0) {
        sep();
        o += "\"edit_index\":" + std::to_string(s.edit_index);
      }
      if (!s.expr.empty()) {
        sep();
        o += "\"expr\":";
        append_json_string(o, s.expr);
      }
      sep();
      o += "\"kind\":\"";
      o += source_kind_name(s.kind);
      o.push_back('"');
      if (s.merged) {
        sep();
        o += "\"merged\":true";
      }
      if (s.original_amount != 0) {
        sep();
        o += "\"original_amount\":" + std::to_string(s.original_amount);
      }
      if (s.seat >= 0) {
        sep();
        o += "\"seat\":" + std::to_string(int(s.seat));
      }
      sep();
      o += "\"street\":\"";
      o += street_key(s.street);
      o += "\"}";
    }
    o += "]}";
  }
  o += "],\"schema\":\"gs.tree_provenance/1\"}";
  return o;
}

void load_tree_provenance(const std::string& bytes, ActionTree& tree) {
  json::Value root;
  try {
    root = json::parse(bytes);
  } catch (const json::ParseError& e) {
    throw FormatError(std::string("gs.sol: tree_provenance section: ") + e.what());
  }
  if (!root.is_object()) throw FormatError("gs.sol: tree_provenance section is not a JSON object");
  try {
    if (root["schema"].as_string("schema") != "gs.tree_provenance/1")
      throw FormatError("gs.sol: unsupported tree_provenance schema");
    const auto& pool_arr = root["pool"].as_array("pool");
    const auto& nodes_arr = root["nodes"].as_array("nodes");
    if (nodes_arr.size() != tree.size())
      throw FormatError("gs.sol: tree_provenance nodes length does not match tree size");
    std::vector<ActionProvenance> pool;
    pool.reserve(pool_arr.size());
    for (size_t pi = 0; pi < pool_arr.size(); ++pi) {
      const json::Value& pe = pool_arr[pi];
      if (!pe.is_object()) throw FormatError("gs.sol: tree_provenance pool entry is not an object");
      ActionProvenance ap;
      if (const json::Value* mt = pe.find("merging_threshold")) {
        const double v = mt->as_number("merging_threshold");
        if (!std::isfinite(v) || v < 0) throw FormatError("gs.sol: invalid tree_provenance merging_threshold");
        ap.merging_threshold = v;
      }
      const auto& srcs = pe["sources"].as_array("sources");
      ap.sources.reserve(srcs.size());
      for (const json::Value& se : srcs) {
        if (!se.is_object()) throw FormatError("gs.sol: tree_provenance source is not an object");
        SizeSource s;
        if (!parse_source_kind(se["kind"].as_string("kind"), s.kind))
          throw FormatError("gs.sol: unknown tree_provenance source kind");
        if (!parse_prov_street(se["street"].as_string("street"), s.street))
          throw FormatError("gs.sol: unknown tree_provenance source street");
        if (const json::Value* v = se.find("seat")) {
          const int64_t si = v->as_int("seat");
          if (si < -1 || si > 1) throw FormatError("gs.sol: tree_provenance seat out of range");
          s.seat = int8_t(si);
        }
        if (const json::Value* v = se.find("expr")) s.expr = v->as_string("expr");
        if (const json::Value* v = se.find("merged")) s.merged = v->as_bool("merged");
        if (const json::Value* v = se.find("original_amount")) {
          const int64_t oa = v->as_int("original_amount");
          if (oa < 0 || oa > int64_t(std::numeric_limits<int32_t>::max()))
            throw FormatError("gs.sol: tree_provenance original_amount out of range");
          s.original_amount = int32_t(oa);
        }
        if (const json::Value* v = se.find("edit_index")) {
          const int64_t ei = v->as_int("edit_index");
          if (ei < -1 || ei > int64_t(std::numeric_limits<int32_t>::max()))
            throw FormatError("gs.sol: tree_provenance edit_index out of range");
          s.edit_index = int32_t(ei);
        }
        if (const json::Value* v = se.find("clamped_min")) s.clamped_min = v->as_bool("clamped_min");
        ap.sources.push_back(std::move(s));
      }
      pool.push_back(std::move(ap));
    }
    std::vector<uint32_t> node_ids(nodes_arr.size(), ActionTree::kNoProvenance);
    for (size_t i = 0; i < nodes_arr.size(); ++i) {
      const int64_t idx = nodes_arr[i].as_int("nodes[i]");
      if (idx == -1) {
        node_ids[i] = ActionTree::kNoProvenance;
      } else if (idx >= 0 && uint64_t(idx) < pool.size()) {
        node_ids[i] = uint32_t(idx);
      } else {
        throw FormatError("gs.sol: tree_provenance node index out of range");
      }
    }
    tree.set_provenance(std::move(pool), std::move(node_ids));
  } catch (const FormatError&) {
    throw;
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: tree_provenance section: ") + e.what());
  }
}

std::string hands_section(const std::array<std::vector<Hole>, 2>& hands, const std::array<std::vector<float>, 2>& weights) {
  std::string b;
  for (int p = 0; p < 2; ++p) {
    if (hands[p].size() != weights[p].size()) throw std::invalid_argument("hands_section: size mismatch");
    put_le<uint32_t>(b, uint32_t(hands[p].size()));
    for (const Hole& x : hands[p]) put_le<uint16_t>(b, uint16_t(combo_index(x)));
    for (float w : weights[p]) put_le<float>(b, w);
  }
  return b;
}

bool has_boards_section(const ActionTree& tree) { return tree.config().initial_street != Street::kRiver; }

std::string boards_section(const TreeLayout& L) {
  const Street initial = L.tree().config().initial_street;
  if (initial == Street::kRiver) return {};
  std::string b;
  if (initial == Street::kFlop) {
    put_le<uint32_t>(b, uint32_t(L.num_boards(Street::kTurn)));
    for (int t = 0; t < L.num_boards(Street::kTurn); ++t) put_le<uint8_t>(b, L.board(Street::kTurn, t).cards[3]);
  } else {
    put_le<uint32_t>(b, 0);
  }
  put_le<uint32_t>(b, uint32_t(L.num_boards(Street::kRiver)));
  for (int r = 0; r < L.num_boards(Street::kRiver); ++r) {
    const BoardInstance& bi = L.board(Street::kRiver, r);
    put_le<uint32_t>(b, initial == Street::kFlop ? uint32_t(bi.parent) : 0u);
    put_le<uint8_t>(b, bi.cards[4]);
  }
  return b;
}

std::vector<uint32_t> street_decisions(const ActionTree& t, Street street) { return decision_nodes(t, street); }
const char* section_street(Street s) { return street_key(s); }

uint32_t crc32(uint32_t crc, const void* data, size_t n) {
  const auto& T = crc_tables().t;
  const auto* p = static_cast<const unsigned char*>(data);
  uint32_t c = ~crc;
  for (; n >= 8; n -= 8, p += 8) {
    uint32_t lo, hi;
    std::memcpy(&lo, p, 4);  // little-endian host (static_assert above)
    std::memcpy(&hi, p + 4, 4);
    lo ^= c;
    c = T[7][lo & 0xFF] ^ T[6][(lo >> 8) & 0xFF] ^ T[5][(lo >> 16) & 0xFF] ^ T[4][lo >> 24] ^ T[3][hi & 0xFF] ^
        T[2][(hi >> 8) & 0xFF] ^ T[1][(hi >> 16) & 0xFF] ^ T[0][hi >> 24];
  }
  for (; n > 0; --n, ++p) c = T[0][(c ^ *p) & 0xFF] ^ (c >> 8);
  return ~c;
}

std::string chunked_section(uint8_t kind, uint64_t records, const RecordWriter& record, int level, bool checksum) {
  struct Chunk {
    std::string data;
    uint64_t raw_len = 0;
    uint32_t first_record = 0;
    uint8_t codec = 0;
  };
  if (records > 0xFFFFFFFFull) throw std::invalid_argument("gs.sol: too many records in one section");
  std::vector<Chunk> chunks;
  std::string cur, rec, comp;
  // A chunk opens with record 0 or with the record that did not fit into the previous chunk; zero-byte records
  // never open one (they stay in the open chunk, leading ones included), so chunk 0 always has first_record 0.
  uint32_t cur_first = 0, crc = 0;
  bool open = false;
  auto flush = [&] {
    if (!open) return;
    open = false;
    Chunk c;
    c.raw_len = cur.size();
    c.first_record = cur_first;
    if (cur.size() >= kChunkMinCompress) {
      comp.resize(ZSTD_compressBound(cur.size()));
      const size_t n = ZSTD_compress(comp.data(), comp.size(), cur.data(), cur.size(), level);
      if (ZSTD_isError(n)) throw std::runtime_error(std::string("zstd: ") + ZSTD_getErrorName(n));
      if (n < cur.size()) {
        c.data.assign(comp.data(), n);
        c.codec = 1;
      }
    }
    if (c.codec == 0) c.data = cur;
    chunks.push_back(std::move(c));
    cur.clear();
  };
  for (uint64_t r = 0; r < records; ++r) {
    rec.clear();
    record(r, rec);
    if (checksum) crc = crc32(crc, rec.data(), rec.size());
    if (open && !cur.empty() && cur.size() + rec.size() > kChunkMaxRaw) flush();
    if (!open) {
      open = true;
      cur_first = uint32_t(r);
    }
    cur += rec;
  }
  flush();
  std::string b;
  put_le<uint8_t>(b, kind);
  put_le<uint8_t>(b, checksum ? kChunkFlagCrc32 : 0);
  put_le<uint8_t>(b, 0);
  put_le<uint8_t>(b, 0);
  put_le<uint32_t>(b, uint32_t(records));
  put_le<uint32_t>(b, uint32_t(chunks.size()));
  put_le<uint32_t>(b, checksum ? crc : 0);
  uint64_t off = 16 + 32 * uint64_t(chunks.size());
  for (const Chunk& c : chunks) {
    put_le<uint64_t>(b, off);
    put_le<uint64_t>(b, c.data.size());
    put_le<uint64_t>(b, c.raw_len);
    put_le<uint32_t>(b, c.first_record);
    put_le<uint8_t>(b, c.codec);
    put_le<uint8_t>(b, 0);
    put_le<uint8_t>(b, 0);
    put_le<uint8_t>(b, 0);
    off += c.data.size();
  }
  b.reserve(size_t(off));
  for (Chunk& c : chunks) {  // freed as copied: the section is in memory about once, not twice
    b += c.data;
    std::string().swap(c.data);
  }
  return b;
}

std::string strategy_section(const Solver& s, Street street) {
  const ActionTree& tree = s.tree();
  const TreeLayout& L = s.layout();
  const auto nodes = decision_nodes(tree, street);
  if (nodes.empty()) return {};
  const uint64_t nb = uint64_t(L.num_boards(street));
  std::vector<float> st;
  return chunked_section(1, uint64_t(nodes.size()) * nb, [&](uint64_t r, std::string& rec) {
    const uint32_t node = nodes[size_t(r / nb)];
    const int b = int(r % nb);
    const TreeNode& n = tree.node(node);
    const int k = n.num_children, actor = n.player;
    const auto& hands = s.hands(actor);
    const int nh = int(hands.size());
    st.resize(size_t(k) * size_t(nh));
    s.average_strategy(NodeRef{node, b}, st.data());
    const CardMask bm = instance_mask(L, street, b);
    uint16_t q[256];
    for (int h = 0; h < nh; ++h) {
      if (hands[size_t(h)].mask() & bm) continue;  // presence packing
      quantize_u16(st.data() + h, size_t(nh), k, q);
      for (int a = 0; a + 1 < k; ++a) put_le<uint16_t>(rec, q[a]);
    }
  });
}

std::string strategy_section_u8(const Solver& s, Street street) {
  const ActionTree& tree = s.tree();
  const TreeLayout& L = s.layout();
  const auto nodes = decision_nodes(tree, street);
  if (nodes.empty()) return {};
  const uint64_t nb = uint64_t(L.num_boards(street));
  std::vector<float> st;
  return chunked_section(2, uint64_t(nodes.size()) * nb, [&](uint64_t r, std::string& rec) {
    const uint32_t node = nodes[size_t(r / nb)];
    const int b = int(r % nb);
    const TreeNode& n = tree.node(node);
    const int k = n.num_children, actor = n.player;
    const auto& hands = s.hands(actor);
    const int nh = int(hands.size());
    st.resize(size_t(k) * size_t(nh));
    s.average_strategy(NodeRef{node, b}, st.data());
    const CardMask bm = instance_mask(L, street, b);
    uint8_t q[256];
    for (int h = 0; h < nh; ++h) {
      if (hands[size_t(h)].mask() & bm) continue;  // presence packing
      quantize_u8(st.data() + h, size_t(nh), k, q);
      for (int a = 0; a + 1 < k; ++a) put_le<uint8_t>(rec, q[a]);
    }
  });
}

std::string state_section(const Solver& s, const Arena& arena, Street street) {
  const ActionTree& tree = s.tree();
  const TreeLayout& L = s.layout();
  if (L.options().strategy_type != StorageType::kF32) throw std::invalid_argument("gs.sol: state needs f32 rows");
  if (L.options().alias_regrets) throw std::invalid_argument("gs.sol: a browse-only solver has no state");
  if (L.options().compact_average)
    throw std::invalid_argument("gs.sol: state needs f32 averages (compact_average is set)");
  if (L.options().half_regrets)
    throw std::invalid_argument("gs.sol: state needs f32 regrets (half_regrets is set)");
  if (L.options().compact_river)
    throw std::invalid_argument("gs.sol: state needs full river rows (compact_river is set)");
  const auto nodes = decision_nodes(tree, street);
  if (nodes.empty()) return {};
  const uint64_t nb = uint64_t(L.num_boards(street));
  return chunked_section(kChunkKindState, uint64_t(nodes.size()) * nb,
                         [&](uint64_t r, std::string& rec) {
                           const uint32_t node = nodes[size_t(r / nb)];
                           const int b = int(r % nb);
                           const TreeNode& n = tree.node(node);
                           const size_t nh = s.hands(n.player).size(), st = size_t(L.strategy_stride(n.player));
                           for (ArrayKind kind : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
                             const float* row = arena.at<float>(L.offset(kind, node, b));
                             for (int a = 0; a < n.num_children; ++a) put(rec, row + size_t(a) * st, nh * sizeof(float));
                           }
                         },
                         kZstdLevelState, /*checksum=*/true);
}

std::string state_header_json(uint32_t iteration) {
  const DcfrParams d;
  json::Value dcfr = json::Value::object();
  dcfr.set("alpha", json::Value::number(d.alpha));
  dcfr.set("beta", json::Value::number(d.beta));
  dcfr.set("gamma", json::Value::number(d.gamma));
  dcfr.set("reset_at_powers_of_4", json::Value::boolean(d.reset_at_powers_of_4));
  json::Value v = json::Value::object();
  v.set("dcfr", dcfr);
  v.set("dtype", json::Value::string("f32"));
  v.set("iteration", json::Value::number(double(iteration)));
  return json::canonical(v);
}

std::string summary_root(Solver& s) {
  const RootValues rv = s.root_values();
  const auto br = s.best_response_values();
  const double pot = double(s.tree().config().starting_pot);
  const double half = 0.5 * pot;
  // Solver::exploitability() from the best response above (gsol_format.md §4.5): with rake the game is not
  // zero-sum and (br0 + br1) / 2 would be short by half the expected rake.
  double expl = 0.5 * (br[0] + br[1]);
  if (s.tree().config().raked()) {
    const auto cur = s.current_values();
    expl = 0.5 * ((br[0] - cur[0]) + (br[1] - cur[1]));
  }
  const double expl_pct = 100.0 * expl / pot;
  json::Value v = json::Value::object();
  v.set("ev", json::Value::array({json::Value::number(rv.game_value[0]), json::Value::number(rv.game_value[1])}));
  v.set("exploitability_chips", json::Value::number(expl));
  v.set("exploitability_pct", json::Value::number(expl_pct));
  v.set("iteration", json::Value::number(double(s.iterations())));
  v.set("mes", json::Value::array({json::Value::number(br[0] + half), json::Value::number(br[1] + half)}));
  return json::canonical(v);
}

// ---------------------------------------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------------------------------------
namespace {
struct OutSection {
  std::string name, codec, street;
  std::string own;                      // the bytes, or
  const std::string* ext = nullptr;     // the caller's (optional sections: a Full save's state is not copied)
  bool required = true;
  const std::string& bytes() const { return ext ? *ext : own; }
};

std::string with_section_table(json::Value h, const std::vector<OutSection>& secs);

std::string assemble_header(const StandardInput& in, const std::vector<OutSection>& secs, const std::string& tree_fp,
                            size_t tree_nodes, const std::string& boards_fp) {
  if (in.save_mode == "full" && in.quant_u8) {
    throw std::invalid_argument("gs.sol: Full save cannot use u8 quantization");
  }
  const bool use_u8 = in.quant_u8 || in.save_mode == "lean";
  json::Value h = json::Value::object();
  h.set("schema", json::Value::string(kSchema));
  h.set("game", json::Value::string(kGameHuPostflop));
  h.set("seats", json::Value::number(2));
  h.set("solution_id", json::Value::string(in.solution_id));
  const std::string mode = (use_u8 && (in.save_mode.empty() || in.save_mode == "standard"))
                               ? std::string("lean")
                               : (in.save_mode.empty() ? std::string("standard") : in.save_mode);
  h.set("save_mode", json::Value::string(mode));
  if (!in.state_json.empty()) h.set("state", json::parse(in.state_json));
  h.set("spot", json::parse(in.spot_json));
  if (!in.spot_key.empty()) h.set("spot_key", json::Value::string(in.spot_key));
  json::Value layout = json::Value::object();
  if (!boards_fp.empty()) layout.set("boards_fingerprint", json::Value::string(boards_fp));
  layout.set("hand_order", json::Value::string("engine"));
  layout.set("isomorphism", json::Value::boolean(in.isomorphism));
  layout.set("quant", json::Value::string(use_u8 ? "u8" : "u16"));
  h.set("layout", layout);
  json::Value tree = json::Value::object();
  tree.set("fingerprint", json::Value::string(tree_fp));
  tree.set("nodes", json::Value::number(double(tree_nodes)));
  tree.set("section", json::Value::string("tree"));
  h.set("tree", tree);
  json::Value prov = json::parse(in.provenance_json.empty() ? "{}" : in.provenance_json);
  if (!prov.is_object()) throw std::invalid_argument("gs.sol: provenance must be a JSON object");
  h.set("provenance", prov);
  return with_section_table(std::move(h), secs);
}

std::string with_section_table(json::Value h, const std::vector<OutSection>& secs) {
  json::Value table = json::Value::array();
  uint64_t off = 0;
  for (const OutSection& s : secs) {
    off = (off + kAlign - 1) / kAlign * kAlign;
    json::Value e = json::Value::object();
    e.set("codec", json::Value::string(s.codec));
    e.set("length", json::Value::number(double(s.bytes().size())));
    e.set("name", json::Value::string(s.name));
    e.set("offset", json::Value::number(double(off)));
    e.set("required", json::Value::boolean(s.required));
    if (!s.street.empty()) e.set("street", json::Value::string(s.street));
    table.mutable_array().push_back(e);
    off += s.bytes().size();
  }
  h.set("sections", table);
  return json::canonical(h);
}

std::vector<OutSection> build_sections(const StandardInput& in, std::string& tree_fp, std::string& boards_fp) {
  if (!in.solver) throw std::invalid_argument("gs.sol: no solver");
  if (in.save_mode == "full" && in.quant_u8) {
    throw std::invalid_argument("gs.sol: Full save cannot use u8 quantization");
  }
  const bool use_u8 = in.quant_u8 || in.save_mode == "lean";
  Solver& s = *in.solver;
  std::vector<OutSection> secs;
  secs.push_back({"tree", "raw", "", tree_section(s.tree())});
  tree_fp = fingerprint(secs.back().bytes());
  secs.push_back({"hands", "raw", "",
                  hands_section({s.hands(0), s.hands(1)}, {s.initial_weights(0), s.initial_weights(1)})});
  if (has_boards_section(s.tree())) {
    secs.push_back({"boards", "raw", "", boards_section(s.layout())});
    boards_fp = fingerprint(secs.back().bytes());
  }
  for (Street st : {Street::kFlop, Street::kTurn, Street::kRiver}) {
    std::string b = use_u8 ? strategy_section_u8(s, st) : strategy_section(s, st);
    if (!b.empty()) secs.push_back({std::string("strategy/") + street_key(st), "chunked", street_key(st), std::move(b)});
  }
  secs.push_back({"summary/root", "json", "",
                  in.summary_root_json.empty() ? summary_root(s) : json::canonical(json::parse(in.summary_root_json))});
  for (const OptionalSection& o : in.optional) {
    for (const OutSection& x : secs)
      if (x.name == o.name) throw std::invalid_argument("gs.sol: duplicate section " + o.name);
    secs.push_back({o.name, o.codec, o.street, {}, &o.bytes, false});
  }
  return secs;
}

void write_all(std::ostream& o, const std::string& header, const std::vector<OutSection>& secs) {
  std::string pre;
  put(pre, kMagic, 6);
  put_le<uint32_t>(pre, kVersion);
  put_le<uint64_t>(pre, header.size());
  pre += header;
  pad_to(pre, kAlign);
  o.write(pre.data(), std::streamsize(pre.size()));
  uint64_t off = 0;
  static const char zeros[kAlign] = {};
  for (const OutSection& s : secs) {
    const uint64_t aligned = (off + kAlign - 1) / kAlign * kAlign;
    o.write(zeros, std::streamsize(aligned - off));
    o.write(s.bytes().data(), std::streamsize(s.bytes().size()));
    off = aligned + s.bytes().size();
  }
}
}  // namespace

std::string standard_bytes(const StandardInput& in) {
  std::string tree_fp, boards_fp;
  const auto secs = build_sections(in, tree_fp, boards_fp);
  const std::string header = assemble_header(in, secs, tree_fp, in.solver->tree().size(), boards_fp);
  std::ostringstream o;
  write_all(o, header, secs);
  return o.str();
}

namespace {
// Forces a file's data (and metadata) to stable storage. On macOS fsync only reaches the drive's cache;
// F_FULLFSYNC asks the drive to flush it (falls back to fsync where the file system does not support it).
bool sync_fd(int fd) {
#ifdef F_FULLFSYNC
  if (::fcntl(fd, F_FULLFSYNC) == 0) return true;
#endif
  return ::fsync(fd) == 0;
}
bool sync_path(const std::string& path, int flags) {
  const int fd = ::open(path.c_str(), flags | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = sync_fd(fd);
  ::close(fd);
  return ok;
}
std::string parent_dir(const std::string& file) {
  const size_t slash = file.find_last_of('/');
  if (slash == std::string::npos) return ".";
  return slash == 0 ? "/" : file.substr(0, slash);
}
}  // namespace

namespace {
// Writes `header` and `secs` to `<file>.tmp-<tag>`, syncs, renames over `file` (gsol_format.md §6). `make`
// builds them (inside the try, so its exceptions become a status).
api::SaveResult write_atomic(const std::string& file, const std::string& tag,
                             const std::function<void(std::string&, std::vector<OutSection>&)>& make);
}  // namespace

api::SaveResult save_standard(const std::string& file, const StandardInput& in) {
  return write_atomic(file, in.solution_id, [&](std::string& header, std::vector<OutSection>& secs) {
    std::string tree_fp, boards_fp;
    secs = build_sections(in, tree_fp, boards_fp);
    header = assemble_header(in, secs, tree_fp, in.solver->tree().size(), boards_fp);
  });
}

namespace {
api::SaveResult write_atomic(const std::string& file, const std::string& tag,
                             const std::function<void(std::string&, std::vector<OutSection>&)>& make) {
  api::SaveResult r;
  const std::string tmp = file + ".tmp-" + tag;
  try {
    std::string header;
    std::vector<OutSection> secs;
    make(header, secs);
    {
      std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
      if (!o) {
        r.status = {api::Code::kIo, "cannot write " + tmp, ""};
        return r;
      }
      write_all(o, header, secs);
      o.flush();
      if (!o) {
        r.status = {api::Code::kIo, "write failed: " + tmp, ""};
        std::remove(tmp.c_str());
        return r;
      }
      r.bytes = uint64_t(o.tellp());
    }
    // Crash safety: the data reaches the disk before the rename can, and the rename before we report success.
    if (!sync_path(tmp, O_RDONLY)) {
      r.status = {api::Code::kIo, "cannot sync " + tmp, ""};
      std::remove(tmp.c_str());
      r.bytes = 0;
      return r;
    }
    if (std::rename(tmp.c_str(), file.c_str()) != 0) {
      r.status = {api::Code::kIo, "cannot rename " + tmp + " to " + file, ""};
      std::remove(tmp.c_str());
      r.bytes = 0;
      return r;
    }
    sync_path(parent_dir(file), O_RDONLY | O_DIRECTORY);  // best effort: some file systems refuse directory syncs
    r.solution_id = tag;
    r.file = file;
  } catch (const std::bad_alloc&) {
    std::remove(tmp.c_str());
    r = {};
    r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
  } catch (const json::ParseError& e) {
    std::remove(tmp.c_str());
    r = {};
    r.status = {api::Code::kInvalidArgument, e.what(), ""};
  } catch (const std::exception& e) {
    std::remove(tmp.c_str());
    r = {};
    r.status = {api::Code::kInternal, e.what(), ""};
  }
  return r;
}
}  // namespace

// ---- Generic container (MC6)
std::string container_bytes(json::Value header, const std::vector<ContainerSection>& sections) {
  std::vector<OutSection> secs;
  for (const ContainerSection& c : sections) secs.push_back({c.name, c.codec, c.street, {}, &c.bytes, c.required});
  const std::string h = with_section_table(std::move(header), secs);
  std::ostringstream o;
  write_all(o, h, secs);
  return o.str();
}

api::SaveResult save_container(const std::string& file, const std::string& solution_id, const json::Value& header,
                               const std::vector<ContainerSection>& sections) {
  return write_atomic(file, solution_id, [&](std::string& h, std::vector<OutSection>& secs) {
    for (const ContainerSection& c : sections) secs.push_back({c.name, c.codec, c.street, {}, &c.bytes, c.required});
    h = with_section_table(header, secs);
  });
}

std::string make_provenance(const api::Progress& p, const std::string& backend, const std::string& options_json,
                            uint32_t iterations) {
  json::Value v = json::Value::object();
  v.set("backend", json::Value::string(backend));
  char ts[32];
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
  gmtime_r(&now, &tm);
  std::strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
  v.set("created", json::Value::string(ts));
  v.set("engine", json::Value::string("hu_postflop"));
  v.set("git", json::Value::string(""));
  v.set("iterations", json::Value::number(double(iterations)));
  v.set("machine", json::Value::string(platform::machine_model()));
  json::Value m = json::Value::object();
  for (const api::Metric& x : p.metrics)
    if (std::isfinite(x.value)) m.set(x.id, json::Value::number(x.value));
  v.set("metrics", m);
  json::Value opts = json::Value::object();
  if (!options_json.empty()) {
    try {
      json::Value o = json::parse(options_json);
      if (o.is_object()) opts = o;
    } catch (const json::ParseError&) {
    }
  }
  v.set("options", opts);
  json::Value tr = json::Value::array();
  const size_t n = std::min({p.trace_iteration.size(), p.trace_seconds.size(), p.trace_value.size()});
  for (size_t i = 0; i < n; ++i)
    if (std::isfinite(p.trace_value[i]) && std::isfinite(p.trace_seconds[i]))
      tr.mutable_array().push_back(json::Value::array({json::Value::number(p.trace_iteration[i]),
                                                       json::Value::number(p.trace_seconds[i]),
                                                       json::Value::number(p.trace_value[i])}));
  v.set("trace", tr);
  v.set("version", json::Value::string("0.1.0"));
  v.set("wall_s", json::Value::number(std::isfinite(p.elapsed_s) ? p.elapsed_s : 0));
  return json::canonical(v);
}

// ---------------------------------------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------------------------------------
const SectionRef* FileInfo::find(const std::string& name) const {
  for (const SectionRef& s : sections)
    if (s.name == name) return &s;
  return nullptr;
}

namespace {
bool known_required(const std::string& n) {
  return n == "tree" || n == "hands" || n == "boards" || n == "strategy/flop" || n == "strategy/turn" ||
         n == "strategy/river" || n == "summary/root";
}
void read_at(std::ifstream& f, uint64_t off, char* dst, uint64_t n, const std::string& path) {
  f.clear();
  f.seekg(std::streamoff(off));
  f.read(dst, std::streamsize(n));
  if (!f || uint64_t(f.gcount()) != n) throw FormatError("gs.sol: truncated file " + path);
}
}  // namespace

FileInfo read_info(const std::string& path) {
  FileInfo fi = read_container(path, [](const std::string&) { return true; });
  // gs.sol/2 holds every engine's solutions (§8); this reader opens heads-up postflop ones.
  try {
    if (const std::string game = fi.header["game"].as_string("game"); game != kGameHuPostflop)
      throw FormatError("gs.sol: a \"" + game + "\" solution is not a heads-up postflop one" +
                        (game == "nlhe_preflop" || game == "nlhe_blueprint" || game == "nlhe_postflop3" ? std::string(" (the nlhe_mccfr engine opens it)")
                         : game == "hu_postflop_omaha" ? std::string(" (the hu_postflop_omaha engine opens it)")  // PL5
                         : game == "mw3_postflop" ? std::string(" (the mw3_postflop engine opens it)")
                                                : std::string(": it needs an engine this version does not have")));
    if (fi.header["seats"].as_int("seats") != 2) throw FormatError("gs.sol: a hu_postflop solution has 2 seats");
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: bad header: ") + e.what());
  }
  for (const SectionRef& s : fi.sections)
    if (s.required && !known_required(s.name)) throw FormatError("gs.sol: unknown required section " + s.name);
  for (const char* r : {"tree", "hands", "summary/root"})
    if (!fi.find(r)) throw FormatError(std::string("gs.sol: missing required section ") + r);
  return fi;
}

FileInfo read_container(const std::string& path, const std::function<bool(const std::string&)>& known_required) {
  FileInfo fi;
  fi.path = path;
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) throw std::runtime_error("cannot open " + path);
  const std::streamoff size = f.tellg();
  if (size < 0) throw std::runtime_error("cannot read " + path);
  fi.file_size = uint64_t(size);
  if (fi.file_size < kPreamble) throw FormatError("not a gs.sol file (too short): " + path);
  char pre[kPreamble];
  read_at(f, 0, pre, kPreamble, path);
  if (std::memcmp(pre, kMagic, 6) != 0) throw FormatError("not a gs.sol file: " + path);
  uint32_t version;
  uint64_t hl;
  std::memcpy(&version, pre + 6, 4);
  std::memcpy(&hl, pre + 10, 8);
  if (version == 1) throw FormatError(kLegacyMessage);
  if (version != kVersion) throw FormatError("unsupported gs.sol version " + std::to_string(version));
  if (hl == 0 || hl > kMaxHeaderBytes || hl > fi.file_size - kPreamble) throw FormatError("gs.sol: bad header length");
  fi.header_text.resize(size_t(hl));
  read_at(f, kPreamble, fi.header_text.data(), hl, path);
  fi.data_start = (kPreamble + hl + kAlign - 1) / kAlign * kAlign;
  try {
    fi.header = json::parse(fi.header_text);
  } catch (const json::ParseError& e) {
    throw FormatError(std::string("gs.sol: header is not JSON: ") + e.what());
  }
  try {
    if (!fi.header.is_object() || fi.header["schema"].as_string("schema") != kSchema)
      throw FormatError("gs.sol: header schema is not gs.sol/2");
    for (const json::Value& e : fi.header["sections"].as_array("sections")) {
      SectionRef s;
      s.name = e["name"].as_string("sections[].name");
      s.codec = e["codec"].as_string("sections[].codec");
      s.required = e["required"].as_bool("sections[].required");
      if (const json::Value* st = e.find("street"); st && !st->is_null()) s.street = st->as_string("street");
      const int64_t off = e["offset"].as_int("sections[].offset"), len = e["length"].as_int("sections[].length");
      if (off < 0 || len < 0) throw FormatError("gs.sol: negative section offset or length");
      s.offset = uint64_t(off);
      s.length = uint64_t(len);
      if (s.offset % kAlign) throw FormatError("gs.sol: unaligned section " + s.name);
      if (fi.data_start > fi.file_size || s.offset > fi.file_size - fi.data_start ||
          s.length > fi.file_size - fi.data_start - s.offset)
        throw FormatError("gs.sol: section " + s.name + " lies outside the file");
      if (s.required && !known_required(s.name)) throw FormatError("gs.sol: unknown required section " + s.name);
      for (const SectionRef& o : fi.sections)
        if (o.name == s.name) throw FormatError("gs.sol: duplicate section " + s.name);
      fi.sections.push_back(std::move(s));
    }
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: bad header: ") + e.what());
  }
  return fi;
}

std::string read_section(const FileInfo& fi, const SectionRef& s) {
  std::ifstream f(fi.path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + fi.path);
  std::string b(size_t(s.length), '\0');
  read_at(f, fi.data_start + s.offset, b.data(), s.length, fi.path);
  return b;
}

std::vector<TreeRecord> parse_tree(const std::string& b) {
  const uint32_t n = get_le<uint32_t>(b, 0);
  if (uint64_t(b.size()) != 4 + uint64_t(n) * kTreeRecordBytes) throw FormatError("gs.sol: tree section size");
  std::vector<TreeRecord> out(n);
  for (uint32_t i = 0; i < n; ++i) {
    const size_t o = 4 + size_t(i) * kTreeRecordBytes;
    TreeRecord& r = out[i];
    r.parent = get_le<uint32_t>(b, o);
    r.kind = get_le<uint8_t>(b, o + 4);
    r.street = get_le<uint8_t>(b, o + 5);
    r.actor = get_le<uint8_t>(b, o + 6);
    r.action = get_le<uint8_t>(b, o + 7);
    r.children = get_le<uint8_t>(b, o + 8);
    r.flags = get_le<uint8_t>(b, o + 9);
    r.child_index = get_le<uint8_t>(b, o + 10);
    r.amount = get_le<int32_t>(b, o + 12);
    r.commit0 = get_le<int32_t>(b, o + 16);
    r.commit1 = get_le<int32_t>(b, o + 20);
    r.pot = get_le<int32_t>(b, o + 24);
    if (r.kind > 3 || r.street < 1 || r.street > 3 || (i > 0 && r.parent >= i) || (i == 0 && r.parent != 0xFFFFFFFFu))
      throw FormatError("gs.sol: bad tree record " + std::to_string(i));
  }
  return out;
}

HandsData parse_hands(const std::string& b) {
  HandsData h;
  size_t off = 0;
  for (int p = 0; p < 2; ++p) {
    const uint32_t n = get_le<uint32_t>(b, off);
    off += 4;
    if (n > uint32_t(kNumCombos)) throw FormatError("gs.sol: too many hands");
    h.combos[p].resize(n);
    h.weights[p].resize(n);
    for (uint32_t i = 0; i < n; ++i, off += 2) {
      h.combos[p][i] = get_le<uint16_t>(b, off);
      if (h.combos[p][i] >= kNumCombos) throw FormatError("gs.sol: bad combo index");
    }
    for (uint32_t i = 0; i < n; ++i, off += 4) h.weights[p][i] = get_le<float>(b, off);
  }
  if (off != b.size()) throw FormatError("gs.sol: hands section size");
  return h;
}

void read_strategy(const FileInfo& fi, const SectionRef& s, const Solver& solver, const StrategySink& sink) {
  if (s.codec != "chunked") throw FormatError("gs.sol: " + s.name + " must be chunked");
  Street street;
  if (s.name == "strategy/flop") street = Street::kFlop;
  else if (s.name == "strategy/turn") street = Street::kTurn;
  else if (s.name == "strategy/river") street = Street::kRiver;
  else throw FormatError("gs.sol: unknown strategy section " + s.name);
  const ActionTree& tree = solver.tree();
  const TreeLayout& L = solver.layout();
  const auto nodes = decision_nodes(tree, street);
  const int nb = L.num_boards(street);
  const uint64_t expected = uint64_t(nodes.size()) * uint64_t(nb);

  std::ifstream f(fi.path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + fi.path);
  if (s.length < 16) throw FormatError("gs.sol: " + s.name + " too short");
  std::string head(16, '\0');
  read_at(f, fi.data_start + s.offset, head.data(), 16, fi.path);
  const uint8_t quant = get_le<uint8_t>(head, 0);
  if (quant != 1 && quant != 2) throw FormatError("gs.sol: unknown quantization in " + s.name);
  if (const json::Value* lay = fi.header.is_object() ? fi.header.find("layout") : nullptr; lay && lay->is_object()) {
    if (const json::Value* q = lay->find("quant")) {
      if (!q->is_string() || (q->as_string() != "u16" && q->as_string() != "u8")) {
        throw FormatError("gs.sol: invalid layout.quant in header");
      }
      const uint8_t expected_quant = q->as_string() == "u8" ? 2 : 1;
      if (quant != expected_quant) {
        throw FormatError("gs.sol: " + s.name + " quantization does not match header layout.quant");
      }
    }
  }
  const uint32_t units = quant == 1 ? 65535u : 255u;
  const size_t qbytes = quant == 1 ? 2 : 1;
  const uint32_t records = get_le<uint32_t>(head, 4), nchunks = get_le<uint32_t>(head, 8);
  if (records != expected)
    throw FormatError("gs.sol: " + s.name + " has " + std::to_string(records) + " records, the tree needs " +
                      std::to_string(expected));
  if (uint64_t(nchunks) * 32 > s.length - 16) throw FormatError("gs.sol: chunk table outside " + s.name);
  std::string table(size_t(nchunks) * 32, '\0');
  if (nchunks) read_at(f, fi.data_start + s.offset + 16, table.data(), table.size(), fi.path);

  uint64_t rec = 0;  // next record: node nodes[rec / nb], board rec % nb
  std::vector<float> st;
  std::string stored, raw;
  size_t pos = 0;
  // Decodes record `rec` from raw[pos...]; returns false (consuming nothing) when it needs bytes and none are left.
  auto decode_one = [&]() -> bool {
    const uint32_t node = nodes[size_t(rec / uint64_t(nb))];
    const int b = int(rec % uint64_t(nb));
    const TreeNode& n = tree.node(node);
    const int k = n.num_children, actor = n.player;
    const auto& hands = solver.hands(actor);
    const int nh = int(hands.size());
    const CardMask bm = instance_mask(L, street, b);
    size_t present = 0;
    for (int h = 0; h < nh; ++h) present += (hands[size_t(h)].mask() & bm) == 0;
    const size_t need = present * size_t(k - 1) * qbytes;
    if (need > 0 && pos == raw.size()) return false;
    if (raw.size() - pos < need) throw FormatError("gs.sol: record crosses a chunk boundary in " + s.name);
    st.assign(size_t(k) * size_t(nh), 1.0f / float(k));
    for (int h = 0; h < nh; ++h) {
      if (hands[size_t(h)].mask() & bm) continue;
      uint32_t sum = 0;
      for (int a = 0; a + 1 < k; ++a) {
        uint32_t v;
        if (qbytes == 2) {
          uint16_t x;
          std::memcpy(&x, raw.data() + pos, 2);
          v = x;
        } else {
          v = uint8_t(raw[pos]);
        }
        pos += qbytes;
        sum += v;
        st[size_t(a) * size_t(nh) + size_t(h)] = float(double(v) / units);
      }
      if (sum > units) throw FormatError("gs.sol: strategy record sums above 1 in " + s.name);
      st[size_t(k - 1) * size_t(nh) + size_t(h)] = float(double(units - sum) / units);
    }
    sink(NodeRef{node, b}, st.data());
    ++rec;
    return true;
  };
  for (uint32_t c = 0; c < nchunks; ++c) {
    const size_t e = size_t(c) * 32;
    const uint64_t off = get_le<uint64_t>(table, e), slen = get_le<uint64_t>(table, e + 8),
                   rlen = get_le<uint64_t>(table, e + 16);
    const uint32_t first = get_le<uint32_t>(table, e + 24);
    const uint8_t codec = get_le<uint8_t>(table, e + 28);
    if (off > s.length || slen > s.length - off) throw FormatError("gs.sol: chunk outside " + s.name);
    if (rlen > kMaxChunkRaw || first != rec || codec > 1 || (codec == 0 && slen != rlen))
      throw FormatError("gs.sol: bad chunk " + std::to_string(c) + " in " + s.name);
    stored.resize(size_t(slen));
    if (slen) read_at(f, fi.data_start + s.offset + off, stored.data(), slen, fi.path);
    if (codec == 1) {
      const unsigned long long fcs = ZSTD_getFrameContentSize(stored.data(), stored.size());
      if (fcs == ZSTD_CONTENTSIZE_ERROR || (fcs != ZSTD_CONTENTSIZE_UNKNOWN && fcs != rlen))
        throw FormatError("gs.sol: bad zstd frame in " + s.name);
      raw.resize(size_t(rlen));
      const size_t n = ZSTD_decompress(raw.data(), raw.size(), stored.data(), stored.size());
      if (ZSTD_isError(n) || n != rlen) throw FormatError("gs.sol: zstd chunk does not decompress in " + s.name);
    } else {
      raw.swap(stored);
    }
    pos = 0;
    while (rec < expected && decode_one()) {
    }
    if (pos != raw.size()) throw FormatError("gs.sol: extra strategy data in " + s.name);
  }
  raw.clear();
  pos = 0;
  while (rec < expected && decode_one()) {  // trailing records without present hands
  }
  if (rec != expected) throw FormatError("gs.sol: " + s.name + " ends early");
}

void load_strategies(const FileInfo& fi, Solver& solver) {
  for (Street st : {Street::kFlop, Street::kTurn, Street::kRiver}) {
    const std::string name = std::string("strategy/") + street_key(st);
    const SectionRef* s = fi.find(name);
    if (decision_nodes(solver.tree(), st).empty()) {
      if (s) throw FormatError("gs.sol: " + name + " for a street without decisions");
      continue;
    }
    if (!s) throw FormatError("gs.sol: missing required section " + name);
    read_strategy(fi, *s, solver, [&](NodeRef at, const float* p) { solver.set_average_strategy(at, p); });
  }
}

// ---------------------------------------------------------------------------------------------------------
// v0.2 reading (E7b)
// ---------------------------------------------------------------------------------------------------------
void read_chunked(const FileInfo& fi, const SectionRef& s, uint8_t kind, uint64_t expected, const RecordSize& record_bytes,
                  const RecordReader& consume, bool require_checksum) {
  if (s.codec != "chunked") throw FormatError("gs.sol: " + s.name + " must be chunked");
  std::ifstream f(fi.path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + fi.path);
  if (s.length < 16) throw FormatError("gs.sol: " + s.name + " too short");
  std::string head(16, '\0');
  read_at(f, fi.data_start + s.offset, head.data(), 16, fi.path);
  if (get_le<uint8_t>(head, 0) != kind) throw FormatError("gs.sol: unexpected record kind in " + s.name);
  const uint8_t flags = get_le<uint8_t>(head, 1);
  if (flags & ~kChunkFlagCrc32) throw FormatError("gs.sol: unknown flags in " + s.name);
  const bool has_crc = (flags & kChunkFlagCrc32) != 0;
  if (require_checksum && !has_crc) throw FormatError("gs.sol: " + s.name + " has no checksum");
  const uint32_t records = get_le<uint32_t>(head, 4), nchunks = get_le<uint32_t>(head, 8),
                 stored_crc = get_le<uint32_t>(head, 12);
  uint32_t crc = 0;
  if (records != expected)
    throw FormatError("gs.sol: " + s.name + " has " + std::to_string(records) + " records, the tree needs " +
                      std::to_string(expected));
  if (uint64_t(nchunks) * 32 > s.length - 16) throw FormatError("gs.sol: chunk table outside " + s.name);
  std::string table(size_t(nchunks) * 32, '\0');
  if (nchunks) read_at(f, fi.data_start + s.offset + 16, table.data(), table.size(), fi.path);
  uint64_t rec = 0;
  std::string stored, raw;
  for (uint32_t c = 0; c < nchunks; ++c) {
    const size_t e = size_t(c) * 32;
    const uint64_t off = get_le<uint64_t>(table, e), slen = get_le<uint64_t>(table, e + 8),
                   rlen = get_le<uint64_t>(table, e + 16);
    const uint32_t first = get_le<uint32_t>(table, e + 24);
    const uint8_t codec = get_le<uint8_t>(table, e + 28);
    if (off > s.length || slen > s.length - off) throw FormatError("gs.sol: chunk outside " + s.name);
    if (rlen > kMaxChunkRaw || first != rec || codec > 1 || (codec == 0 && slen != rlen))
      throw FormatError("gs.sol: bad chunk " + std::to_string(c) + " in " + s.name);
    stored.resize(size_t(slen));
    if (slen) read_at(f, fi.data_start + s.offset + off, stored.data(), slen, fi.path);
    if (codec == 1) {
      const unsigned long long fcs = ZSTD_getFrameContentSize(stored.data(), stored.size());
      if (fcs == ZSTD_CONTENTSIZE_ERROR || (fcs != ZSTD_CONTENTSIZE_UNKNOWN && fcs != rlen))
        throw FormatError("gs.sol: bad zstd frame in " + s.name);
      raw.resize(size_t(rlen));
      const size_t n = ZSTD_decompress(raw.data(), raw.size(), stored.data(), stored.size());
      if (ZSTD_isError(n) || n != rlen) throw FormatError("gs.sol: zstd chunk does not decompress in " + s.name);
    } else {
      raw.swap(stored);
    }
    if (has_crc) crc = crc32(crc, raw.data(), raw.size());
    size_t pos = 0;
    while (rec < expected) {
      const size_t need = record_bytes(rec);
      if (need > 0 && pos == raw.size()) break;
      if (raw.size() - pos < need) throw FormatError("gs.sol: record crosses a chunk boundary in " + s.name);
      consume(rec, raw.data() + pos);
      pos += need;
      ++rec;
    }
    if (pos != raw.size()) throw FormatError("gs.sol: extra data in " + s.name);
  }
  while (rec < expected && record_bytes(rec) == 0) consume(rec++, nullptr);
  if (rec != expected) throw FormatError("gs.sol: " + s.name + " ends early");
  if (has_crc && crc != stored_crc) throw FormatError("gs.sol: " + s.name + " is damaged (checksum mismatch)");
}

uint32_t state_iteration(const FileInfo& fi) {
  const json::Value* st = fi.header.find("state");
  if (!st || !st->is_object()) throw FormatError("gs.sol: not a Full save (no state in the header)");
  try {
    if ((*st)["dtype"].as_string("state.dtype") != "f32") throw FormatError("gs.sol: unknown state dtype");
    const int64_t it = (*st)["iteration"].as_int("state.iteration");
    if (it < 0 || it > int64_t(0xFFFFFFFF)) throw FormatError("gs.sol: bad state.iteration");
    if (const json::Value* d = st->find("dcfr"); d && d->is_object()) {
      const DcfrParams def;
      if ((*d)["alpha"].as_number("dcfr.alpha") != def.alpha || (*d)["beta"].as_number("dcfr.beta") != def.beta ||
          (*d)["gamma"].as_number("dcfr.gamma") != def.gamma ||
          (*d)["reset_at_powers_of_4"].as_bool("dcfr.reset_at_powers_of_4") != def.reset_at_powers_of_4)
        throw FormatError("gs.sol: the state was solved with other DCFR parameters");
    }
    return uint32_t(it);
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: bad state header: ") + e.what());
  }
}

void load_state(const FileInfo& fi, const ActionTree& tree, const TreeLayout& L, Arena& arena) {
  if (L.options().strategy_type != StorageType::kF32 || L.options().alias_regrets ||
      L.options().compact_average || L.options().compact_river || L.options().half_regrets)
    throw std::invalid_argument("gs.sol: the solver cannot hold a training state");
  for (Street street : {Street::kFlop, Street::kTurn, Street::kRiver}) {
    const auto nodes = decision_nodes(tree, street);
    const std::string name = std::string("state/") + street_key(street);
    const SectionRef* s = fi.find(name);
    if (nodes.empty()) {
      if (s) throw FormatError("gs.sol: " + name + " for a street without decisions");
      continue;
    }
    if (!s) throw FormatError("gs.sol: missing section " + name + " (a Full save needs one per street)");
    const uint64_t nb = uint64_t(L.num_boards(street));
    auto bytes = [&](uint64_t r) {
      const TreeNode& n = tree.node(nodes[size_t(r / nb)]);
      return 2 * size_t(n.num_children) * size_t(L.num_hands(n.player)) * sizeof(float);
    };
    read_chunked(
        fi, *s, kChunkKindState, uint64_t(nodes.size()) * nb, bytes,
        [&](uint64_t r, const char* p) {
          const uint32_t node = nodes[size_t(r / nb)];
          const int b = int(r % nb);
          const TreeNode& n = tree.node(node);
          const size_t nh = size_t(L.num_hands(n.player)), st = size_t(L.strategy_stride(n.player));
          for (ArrayKind kind : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
            float* row = arena.at<float>(L.offset(kind, node, b));
            for (int a = 0; a < n.num_children; ++a, p += nh * sizeof(float)) {
              float* dst = row + size_t(a) * st;
              std::memcpy(dst, p, nh * sizeof(float));
              // Regrets are finite, cumulative strategies finite and >= 0: anything else is damage the
              // solver would carry into every later iteration (and the next save could not write).
              for (size_t h = 0; h < nh; ++h)
                if (!std::isfinite(dst[h]) || (kind == ArrayKind::kCumStrategy && dst[h] < 0.f))
                  throw FormatError("gs.sol: " + name + " holds an invalid " +
                                    (kind == ArrayKind::kRegret ? "regret" : "cumulative strategy") + " value");
            }
          }
        },
        /*require_checksum=*/true);
  }
}

void read_values(const FileInfo& fi, const SectionRef& s, const Solver& solver, const ValuesSink& sink) {
  Street street;
  if (s.name == "values/flop") street = Street::kFlop;
  else if (s.name == "values/turn") street = Street::kTurn;
  else throw FormatError("gs.sol: unknown values section " + s.name);
  const ActionTree& tree = solver.tree();
  const auto nodes = decision_nodes(tree, street);
  const uint64_t nb = uint64_t(solver.layout().num_boards(street));
  const std::array<size_t, 2> nh{solver.hands(0).size(), solver.hands(1).size()};
  const size_t bytes = 2 * 4 + (nh[0] + nh[1]) * 4;  // per seat: f32 scale, i16 EV, u16 equity
  std::vector<float> ev, eq;
  read_chunked(fi, s, kChunkKindValues, uint64_t(nodes.size()) * nb, [&](uint64_t) { return bytes; },
               [&](uint64_t r, const char* p) {
                 const NodeRef at{nodes[size_t(r / nb)], int(r % nb)};
                 for (int seat = 0; seat < 2; ++seat) {
                   float scale;
                   std::memcpy(&scale, p, 4);
                   p += 4;
                   const size_t n = nh[size_t(seat)];
                   ev.resize(n);
                   eq.resize(n);
                   for (size_t h = 0; h < n; ++h, p += 2) {
                     int16_t q;
                     std::memcpy(&q, p, 2);
                     ev[h] = q == kNoValueI16 ? std::numeric_limits<float>::quiet_NaN() : float(double(q) * scale);
                   }
                   for (size_t h = 0; h < n; ++h, p += 2) {
                     uint16_t q;
                     std::memcpy(&q, p, 2);
                     eq[h] = float(double(q) / 65535.0);
                   }
                   sink(at, seat, ev.data(), eq.data());
                 }
               });
}

}  // namespace gs::solfile
