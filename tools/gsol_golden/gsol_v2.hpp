// Hand-made gs.sol/2 writer and reader for the C9 golden (docs/design/gsol_format.md: §1-7 the sections, §8.6
// heads-up postflop solutions in gs.sol/2 since MC0b). Independent of the
// production writer (E7a), which must produce the same bytes for the same input; both are checked by
// tests/api/test_gsol.cpp. Header-only; used by tools/gsol_golden (writes the golden) and the test.
//
// Scope: Standard mode, u16 strategies, sections tree / hands / strategy/<street> / summary/root. Chunks
// below 4096 raw bytes are stored raw (codec 0), so this writer needs no zstd; the reader rejects zstd
// chunks (E7a's reader handles them).
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/solver.hpp"

namespace gs::gsol {

inline constexpr char kMagic[6] = {'G', 'S', 'S', 'O', 'L', '\0'};
inline constexpr uint32_t kVersion = 2;
inline constexpr size_t kAlign = 64;
inline constexpr size_t kTreeRecord = 32;
inline constexpr size_t kChunkMaxRaw = 1u << 20;
inline constexpr size_t kChunkMinCompress = 4096;

// ---- little-endian byte helpers
inline void put(std::string& b, const void* p, size_t n) { b.append(static_cast<const char*>(p), n); }
template <class T>
void put_le(std::string& b, T v) {
  static_assert(std::is_integral_v<T> || std::is_floating_point_v<T>);
  unsigned char tmp[sizeof(T)];
  std::memcpy(tmp, &v, sizeof(T));  // host is little-endian (arm64, x86-64); asserted below
  put(b, tmp, sizeof(T));
}
static_assert(std::endian::native == std::endian::little, "gs.sol writer assumes a little-endian host");
template <class T>
T get_le(const std::string& b, size_t off) {
  if (off + sizeof(T) > b.size()) throw std::runtime_error("gs.sol: read past end");
  T v;
  std::memcpy(&v, b.data() + off, sizeof(T));
  return v;
}
inline void pad_to(std::string& b, size_t base, size_t align) {
  while ((b.size() - base) % align) b.push_back('\0');
}

inline uint64_t fnv1a64(const char* p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= static_cast<unsigned char>(p[i]);
    h *= 0x100000001b3ull;
  }
  return h;
}
inline std::string hex64(uint64_t v) {
  char s[17];
  for (int i = 15; i >= 0; --i, v >>= 4) s[i] = "0123456789abcdef"[v & 15];
  s[16] = 0;
  return s;
}
// Shortest round-trip number, integral values as integers (canonical JSON, schemas/README.md §3).
inline std::string num(double d) {
  if (std::isfinite(d) && d == std::floor(d) && std::fabs(d) < 9007199254740992.0) return std::to_string(int64_t(d));
  char buf[64];
  auto r = std::to_chars(buf, buf + sizeof buf, d);
  return std::string(buf, r.ptr);
}

// ---- tree section (docs/design/gsol_format.md §4.1)
inline std::string tree_section(const ActionTree& tree) {
  std::string b;
  put_le<uint32_t>(b, uint32_t(tree.size()));
  const int pot0 = tree.config().starting_pot;
  // action index of each node at its parent
  std::vector<uint8_t> child_index(tree.size(), 0xFF);
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const auto ch = tree.children(i);
    for (size_t a = 0; a < ch.size(); ++a) child_index[ch[a]] = uint8_t(a);
  }
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    const size_t start = b.size();
    put_le<uint32_t>(b, n.parent < 0 ? 0xFFFFFFFFu : uint32_t(n.parent));
    put_le<uint8_t>(b, uint8_t(n.kind));                       // 0 decision, 1 chance, 2 fold, 3 showdown
    put_le<uint8_t>(b, uint8_t(street_index(n.street) + 1));   // C1 numbering: 1 flop, 2 turn, 3 river
    put_le<uint8_t>(b, n.kind == NodeKind::kDecision || n.kind == NodeKind::kFold ? n.player : uint8_t(0xFF));
    put_le<uint8_t>(b, uint8_t(n.action.kind));                // engine ActionKind (0 none ... 7 all-in)
    put_le<uint8_t>(b, n.num_children);
    put_le<uint8_t>(b, uint8_t(n.runout ? 1 : 0));
    put_le<uint8_t>(b, child_index[i]);                        // 0xFF for the root
    put_le<uint8_t>(b, 0);
    put_le<int32_t>(b, n.action.amount);
    put_le<int32_t>(b, n.commit[0]);
    put_le<int32_t>(b, n.commit[1]);
    put_le<int32_t>(b, pot0 + n.commit[0] + n.commit[1]);
    put_le<uint32_t>(b, 0);
    if (b.size() - start != kTreeRecord) throw std::logic_error("tree record size");
  }
  return b;
}

// ---- hands section (§4.2)
inline std::string hands_section(const Solver& s) {
  std::string b;
  for (int p = 0; p < 2; ++p) {
    const auto& h = s.hands(p);
    put_le<uint32_t>(b, uint32_t(h.size()));
    for (const Hole& x : h) put_le<uint16_t>(b, uint16_t(combo_index(x)));
    for (float w : s.initial_weights(p)) put_le<float>(b, w);
  }
  return b;
}

// ---- u16 quantization (§4.4): largest-remainder rounding of one hand's k action probabilities to integers
// summing to 65535. p[a * stride] is action a. Every action, the last included, is within 1/65535 of p_a / Σp.
inline void quantize_u16(const float* p, size_t stride, int k, uint16_t* q) {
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
  // Hand out the remaining units (< k) to the largest fractional parts, ties to the lower action index.
  for (uint32_t r = total; r < kUnits; ++r) {
    int best = -1;
    double best_frac = -1;
    for (int a = 0; a < k; ++a) {
      const double frac = x[a] - q[a];
      if (frac > best_frac) best = a, best_frac = frac;
    }
    ++q[best];
    x[best] = q[best];  // a unit already given: its fractional part is used up
  }
}

// ---- strategy/<street> section (§4.4), single-board (river-rooted) layout: one instance per node.
inline std::string strategy_section(const Solver& s, const std::vector<Card>& board, Street street) {
  const ActionTree& tree = s.tree();
  CardMask bm = 0;
  for (Card c : board) bm |= CardMask{1} << c;
  std::string raw;
  uint32_t records = 0;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    if (n.kind != NodeKind::kDecision || n.street != street) continue;
    const int k = n.num_children, actor = n.player;
    const auto& hands = s.hands(actor);
    const int nh = int(hands.size());
    std::vector<float> st(size_t(k) * nh);
    s.average_strategy(NodeRef{i, 0}, st.data());
    for (int h = 0; h < nh; ++h) {
      if (hands[h].mask() & bm) continue;  // presence packing: blocked by the instance board
      uint16_t q[256];
      quantize_u16(st.data() + h, size_t(nh), k, q);
      for (int a = 0; a + 1 < k; ++a) put_le<uint16_t>(raw, q[a]);
    }
    ++records;
  }
  if (raw.size() >= kChunkMinCompress) throw std::runtime_error("golden writer stores raw chunks only");
  std::string b;
  put_le<uint8_t>(b, 1);  // quant: 1 = u16
  put_le<uint8_t>(b, 0);
  put_le<uint8_t>(b, 0);
  put_le<uint8_t>(b, 0);
  put_le<uint32_t>(b, records);
  put_le<uint32_t>(b, 1);  // chunk count
  put_le<uint32_t>(b, 0);
  const uint64_t data_off = b.size() + 32;  // after the one-entry chunk table
  put_le<uint64_t>(b, data_off);
  put_le<uint64_t>(b, raw.size());  // stored length
  put_le<uint64_t>(b, raw.size());  // raw length
  put_le<uint32_t>(b, 0);           // first record
  put_le<uint8_t>(b, 0);            // codec raw
  put_le<uint8_t>(b, 0);
  put_le<uint8_t>(b, 0);
  put_le<uint8_t>(b, 0);
  b += raw;
  return b;
}

struct Section {
  std::string name, codec, street;  // street "" = null
  bool required = true;
  std::string bytes;
};

// Assembles the file: magic | version | header_len | header JSON | pad | sections (64-aligned).
// `header_fields` are the canonical JSON members other than "sections" (already serialized, sorted).
inline std::string assemble(const std::map<std::string, std::string>& header_fields, const std::vector<Section>& sections) {
  std::string data;
  std::string table = "[";
  for (size_t i = 0; i < sections.size(); ++i) {
    pad_to(data, 0, kAlign);
    const Section& s = sections[i];
    table += std::string(i ? "," : "") + "{\"codec\":\"" + s.codec + "\",\"length\":" + std::to_string(s.bytes.size()) +
             ",\"name\":\"" + s.name + "\",\"offset\":" + std::to_string(data.size()) +
             ",\"required\":" + (s.required ? "true" : "false") +
             (s.street.empty() ? "" : ",\"street\":\"" + s.street + "\"") + "}";
    data += s.bytes;
  }
  table += "]";
  std::map<std::string, std::string> fields = header_fields;
  fields["sections"] = table;
  std::string header = "{";
  bool first = true;
  for (const auto& [k, v] : fields) {  // std::map: keys sorted by byte value = code point for ASCII keys
    header += std::string(first ? "" : ",") + "\"" + k + "\":" + v;
    first = false;
  }
  header += "}";
  std::string out;
  put(out, kMagic, 6);
  put_le<uint32_t>(out, kVersion);
  put_le<uint64_t>(out, header.size());
  out += header;
  pad_to(out, 0, kAlign);
  out += data;
  return out;
}

// ---- minimal reader (structure only; JSON fields located by the test)
struct Parsed {
  uint32_t version = 0;
  std::string header;  // JSON text
  size_t data_start = 0;
};
inline Parsed parse(const std::string& file) {
  if (file.size() < 18 || std::memcmp(file.data(), kMagic, 6) != 0) throw std::runtime_error("gs.sol: bad magic");
  Parsed p;
  p.version = get_le<uint32_t>(file, 6);
  const uint64_t hl = get_le<uint64_t>(file, 10);
  if (18 + hl > file.size()) throw std::runtime_error("gs.sol: truncated header");
  p.header = file.substr(18, hl);
  p.data_start = (18 + hl + kAlign - 1) / kAlign * kAlign;
  return p;
}

}  // namespace gs::gsol
