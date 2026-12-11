#include "gsol/omaha_sol.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include "gpusolver/hand_space.hpp"
#include "gsol/hu_solution.hpp"
#include "spot/spot.hpp"

namespace gs::solfile {

namespace {

template <class T>
void put_le(std::string& b, T v) {
  char tmp[sizeof(T)];
  std::memcpy(tmp, &v, sizeof(T));
  b.append(tmp, sizeof(T));
}
template <class T>
T get_le(const std::string& b, size_t off) {
  if (off > b.size() || sizeof(T) > b.size() - off) throw FormatError("gs.sol: read past the end of a section");
  T v;
  std::memcpy(&v, b.data() + off, sizeof(T));
  return v;
}

CardMask instance_mask(const OmahaSolver& s, Street street, int b) {
  const BoardInstance& bi = s.board(street, b);
  CardMask m = 0;
  for (int i = 0; i < bi.num_cards; ++i) m |= card_bit(bi.cards[size_t(i)]);
  return m;
}

CardMask root_mask(const OmahaSolver& s) { return mask_of(s.root_board()); }

// Per-card and per-card-pair counts of both seats' hands: present hands of an instance without a pass over them.
std::array<spot::HandCardCounts, 2> card_counts(const OmahaSolver& s) {
  std::array<spot::HandCardCounts, 2> c;
  for (int p = 0; p < 2; ++p)
    for (CardMask m : s.hands(p).masks) c[size_t(p)].add(m);
  return c;
}

// Raw bytes of record (node, board) of a street: (k - 1) u16 values per present hand of the actor.
struct RecordSizes {
  const OmahaSolver& s;
  Street street;
  const std::vector<uint32_t>& nodes;
  std::array<spot::HandCardCounts, 2> counts;
  CardMask root;
  RecordSizes(const OmahaSolver& solver, Street st, const std::vector<uint32_t>& n)
      : s(solver), street(st), nodes(n), counts(card_counts(solver)), root(root_mask(solver)) {}
  uint64_t present(uint32_t node, int b) const {
    return uint64_t(counts[s.tree().node(node).player].present(instance_mask(s, street, b) & ~root));
  }
  uint64_t bytes(uint64_t r) const {
    const uint64_t nb = uint64_t(s.num_boards(street));
    const uint32_t node = nodes[size_t(r / nb)];
    return present(node, int(r % nb)) * uint64_t(s.tree().node(node).num_children - 1) * 2;
  }
};

std::string mb(uint64_t b) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f MB", double(b) / 1e6);
  return buf;
}

const char* sname(Street s) { return section_street(s); }

bool known_required(const std::string& n) {
  return n == "tree" || n == "hands" || n == "boards" || n == "strategy/flop" || n == "strategy/turn" ||
         n == "strategy/river" || n == "summary/root";
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Sections
// ---------------------------------------------------------------------------------------------------------
std::string omaha_hands_section(const std::array<HandSet, 2>& hands) {
  std::string b;
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = hands[size_t(p)];
    if (h.weights.size() != h.ids.size()) throw std::invalid_argument("omaha_hands_section: size mismatch");
    put_le<uint32_t>(b, uint32_t(h.ids.size()));
    for (HandIndex id : h.ids) put_le<uint32_t>(b, id);
    for (float w : h.weights) put_le<float>(b, w);
  }
  return b;
}

std::string omaha_boards_section(const OmahaSolver& s) {
  const Street initial = s.tree().config().initial_street;
  if (initial == Street::kRiver) return {};
  std::string b;
  if (initial == Street::kFlop) {
    put_le<uint32_t>(b, uint32_t(s.num_boards(Street::kTurn)));
    for (int t = 0; t < s.num_boards(Street::kTurn); ++t) put_le<uint8_t>(b, s.board(Street::kTurn, t).cards[3]);
  } else {
    put_le<uint32_t>(b, 0);
  }
  put_le<uint32_t>(b, uint32_t(s.num_boards(Street::kRiver)));
  for (int r = 0; r < s.num_boards(Street::kRiver); ++r) {
    const BoardInstance& bi = s.board(Street::kRiver, r);
    put_le<uint32_t>(b, initial == Street::kFlop ? uint32_t(bi.parent) : 0u);
    put_le<uint8_t>(b, bi.cards[4]);
  }
  return b;
}

std::string omaha_strategy_section(const OmahaSolver& s, Street street, uint64_t max_record) {
  const ActionTree& tree = s.tree();
  const std::vector<uint32_t> nodes = street_decisions(tree, street);
  if (nodes.empty()) return {};
  const uint64_t nb = uint64_t(s.num_boards(street));
  const uint64_t records = uint64_t(nodes.size()) * nb;
  const RecordSizes sizes(s, street, nodes);
  // The reader's bound per chunk (gsol_format.md §5): a record above it cannot be stored (pl5.md §2.1).
  for (uint64_t r = 0; r < records; ++r)
    if (const uint64_t b = sizes.bytes(r); b > max_record)
      throw UnsupportedSave("a " + std::string(sname(street)) + " strategy record of " + mb(b) +
                            " is above the file format's " + mb(max_record) +
                            " per record: narrow the ranges or the tree to save this solution");
  std::vector<float> st;
  std::vector<uint16_t> q(static_cast<size_t>(kMaxActions));
  return chunked_section(1, records, [&](uint64_t r, std::string& rec) {
    const uint32_t node = nodes[size_t(r / nb)];
    const int b = int(r % nb);
    const TreeNode& n = tree.node(node);
    const int k = n.num_children;
    const HandSet& hands = s.hands(n.player);
    const int nh = hands.size();
    st.resize(size_t(k) * size_t(nh));
    s.average_strategy(NodeRef{node, b}, st.data());
    const CardMask bm = instance_mask(s, street, b);
    rec.reserve(size_t(sizes.bytes(r)));
    for (int h = 0; h < nh; ++h) {
      if (hands.masks[size_t(h)] & bm) continue;  // presence packing
      quantize_u16(st.data() + h, size_t(nh), k, q.data());
      for (int a = 0; a + 1 < k; ++a) put_le<uint16_t>(rec, q[size_t(a)]);
    }
  });
}

std::string omaha_summary_json(const OmahaSummary& s) {
  json::Value v = json::Value::object();
  v.set("ev", json::Value::array({json::Value::number(s.ev[0]), json::Value::number(s.ev[1])}));
  v.set("exploitability_chips", json::Value::number(s.exploitability_chips));
  v.set("exploitability_pct", json::Value::number(s.exploitability_pct));
  v.set("iteration", json::Value::number(double(s.iteration)));
  v.set("mes", json::Value::array({json::Value::number(s.mes[0]), json::Value::number(s.mes[1])}));
  return json::canonical(v);
}

// ---------------------------------------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------------------------------------
namespace {

std::vector<ContainerSection> make_sections(const OmahaSaveInput& in, json::Value& header) {
  if (!in.solver) throw std::invalid_argument("gs.sol: no solver");
  const OmahaSolver& s = *in.solver;
  const ActionTree& tree = s.tree();
  if (!in.rivers && tree.config().initial_street == Street::kRiver)
    throw UnsupportedSave("a river root has no rivers to leave out: save Standard");
  std::vector<ContainerSection> secs;
  secs.push_back({"tree", "raw", "", tree_section(tree), true});
  const std::string tree_fp = fingerprint(secs.back().bytes);
  secs.push_back({"hands", "raw", "", omaha_hands_section({s.hands(0), s.hands(1)}), true});
  std::string boards_fp;
  if (tree.config().initial_street != Street::kRiver) {
    secs.push_back({"boards", "raw", "", omaha_boards_section(s), true});
    boards_fp = fingerprint(secs.back().bytes);
  }
  for (Street st : {Street::kFlop, Street::kTurn, Street::kRiver}) {
    if (st == Street::kRiver && !in.rivers) continue;
    std::string b = omaha_strategy_section(s, st, in.max_record);
    if (!b.empty())
      secs.push_back({std::string("strategy/") + sname(st), "chunked", sname(st), std::move(b), true});
  }
  if (in.summary_root_json.empty()) throw std::invalid_argument("gs.sol: no summary/root");
  secs.push_back({"summary/root", "json", "", json::canonical(json::parse(in.summary_root_json)), true});
  for (const OptionalSection& o : in.optional) {
    for (const ContainerSection& x : secs)
      if (x.name == o.name) throw std::invalid_argument("gs.sol: duplicate section " + o.name);
    secs.push_back({o.name, o.codec, o.street, o.bytes, false});
  }

  json::Value h = json::Value::object();
  h.set("schema", json::Value::string(kSchema));
  h.set("game", json::Value::string(kGameHuPostflopOmaha));
  h.set("seats", json::Value::number(2));
  h.set("solution_id", json::Value::string(in.solution_id));
  h.set("save_mode", json::Value::string(in.rivers ? "standard" : "no_rivers"));
  h.set("spot", json::parse(in.spot_json));
  if (!in.spot_key.empty()) h.set("spot_key", json::Value::string(in.spot_key));
  const int k = hole_cards(s.variant());
  json::Value hs = json::Value::object();
  hs.set("cards", json::Value::number(k));
  hs.set("count", json::Value::number(double(HandSpace(k).size())));
  hs.set("order", json::Value::string("colex"));
  hs.set("variant", json::Value::string(std::string(variant_name(s.variant()))));
  json::Value layout = json::Value::object();
  if (!boards_fp.empty()) layout.set("boards_fingerprint", json::Value::string(boards_fp));
  layout.set("hand_order", json::Value::string("engine"));
  layout.set("hand_space", hs);
  layout.set("isomorphism", json::Value::boolean(false));
  layout.set("quant", json::Value::string("u16"));
  h.set("layout", layout);
  json::Value t = json::Value::object();
  t.set("fingerprint", json::Value::string(tree_fp));
  t.set("nodes", json::Value::number(double(tree.size())));
  t.set("section", json::Value::string("tree"));
  h.set("tree", t);
  json::Value prov = json::parse(in.provenance_json.empty() ? "{}" : in.provenance_json);
  if (!prov.is_object()) throw std::invalid_argument("gs.sol: provenance must be a JSON object");
  h.set("provenance", prov);
  header = std::move(h);
  return secs;
}

}  // namespace

std::string omaha_file_bytes(const OmahaSaveInput& in) {
  json::Value h;
  const auto secs = make_sections(in, h);
  return container_bytes(std::move(h), secs);
}

api::SaveResult save_omaha(const std::string& file, const OmahaSaveInput& in) {
  api::SaveResult r;
  try {
    json::Value h;
    const auto secs = make_sections(in, h);
    return save_container(file, in.solution_id, h, secs);
  } catch (const UnsupportedSave& e) {
    r.status = {api::Code::kUnsupported, e.what(), ""};
  } catch (const std::bad_alloc&) {
    r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
  } catch (const json::ParseError& e) {
    r.status = {api::Code::kInvalidArgument, e.what(), ""};
  } catch (const std::exception& e) {
    r.status = {api::Code::kInternal, e.what(), ""};
  }
  return r;
}

// ---------------------------------------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------------------------------------
FileInfo read_omaha_info(const std::string& path) {
  FileInfo fi = read_container(path, known_required);
  try {
    if (const std::string game = fi.header["game"].as_string("game"); game != kGameHuPostflopOmaha)
      throw FormatError("gs.sol: a \"" + game + "\" solution is not a heads-up postflop PLO one");
    if (fi.header["seats"].as_int("seats") != 2) throw FormatError("gs.sol: a hu_postflop_omaha solution has 2 seats");
    const json::Value* sm = fi.header.find("save_mode");
    const std::string mode = sm && sm->is_string() ? sm->as_string() : std::string("standard");
    if (mode != "standard" && mode != "no_rivers")
      throw std::domain_error("gs.sol: save mode " + mode + " cannot be opened by this version");
    const json::Value& layout = fi.header["layout"];
    if (!layout.is_object()) throw FormatError("gs.sol: header has no layout");
    if (const json::Value* q = layout.find("quant"); q && (!q->is_string() || q->as_string() != "u16"))
      throw FormatError("gs.sol: a hu_postflop_omaha file stores u16 strategies");
    if (const json::Value* iso = layout.find("isomorphism"); iso && iso->is_bool() && iso->as_bool())
      throw std::domain_error("gs.sol: suit isomorphism in a PLO file cannot be opened by this version");
    const json::Value& hs = layout["hand_space"];
    if (!hs.is_object()) throw FormatError("gs.sol: layout.hand_space is missing");
    const int64_t k = hs["cards"].as_int("layout.hand_space.cards");
    const auto v = parse_variant(hs["variant"].as_string("layout.hand_space.variant"));
    if (!v || *v == Variant::kNlhe || hole_cards(*v) != k)
      throw FormatError("gs.sol: layout.hand_space names no K-card PLO variant");
    if (hs["order"].as_string("layout.hand_space.order") != "colex" ||
        hs["count"].as_int("layout.hand_space.count") != int64_t(HandSpace(int(k)).size()))
      throw FormatError("gs.sol: layout.hand_space is not the colex space of " + std::to_string(k) + "-card hands");
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: bad header: ") + e.what());
  }
  for (const char* r : {"tree", "hands", "summary/root"})
    if (!fi.find(r)) throw FormatError(std::string("gs.sol: missing required section ") + r);
  return fi;
}

bool omaha_rivers_stored(const FileInfo& fi) {
  const json::Value* sm = fi.header.find("save_mode");
  return !(sm && sm->is_string() && sm->as_string() == "no_rivers");
}

OmahaHandsData parse_omaha_hands(const std::string& b, HandIndex count) {
  OmahaHandsData h;
  size_t off = 0;
  for (int p = 0; p < 2; ++p) {
    const uint32_t n = get_le<uint32_t>(b, off);
    off += 4;
    if (n > count || uint64_t(n) * 8 > b.size() - off) throw FormatError("gs.sol: hands section size");
    h.ids[size_t(p)].resize(n);
    h.weights[size_t(p)].resize(n);
    for (uint32_t i = 0; i < n; ++i, off += 4) {
      const HandIndex id = get_le<uint32_t>(b, off);
      if (id >= count || (i > 0 && id <= h.ids[size_t(p)][i - 1])) throw FormatError("gs.sol: bad hand id");
      h.ids[size_t(p)][i] = id;
    }
    for (uint32_t i = 0; i < n; ++i, off += 4) {
      const float w = get_le<float>(b, off);
      if (!(w > 0.f) || !std::isfinite(w)) throw FormatError("gs.sol: bad hand weight");
      h.weights[size_t(p)][i] = w;
    }
  }
  if (off != b.size()) throw FormatError("gs.sol: hands section size");
  return h;
}

std::array<int, 2> omaha_hand_counts_of(const FileInfo& fi) {
  const SectionRef* s = fi.find("hands");
  if (!s) throw FormatError("gs.sol: missing required section hands");
  const std::string b = read_section(fi, *s);
  const uint32_t n0 = get_le<uint32_t>(b, 0);
  const uint64_t off1 = 4 + uint64_t(n0) * 8;
  if (off1 > b.size()) throw FormatError("gs.sol: hands section size");
  const uint32_t n1 = get_le<uint32_t>(b, size_t(off1));
  if (off1 + 4 + uint64_t(n1) * 8 != b.size() || n0 == 0 || n1 == 0 || n0 > INT32_MAX || n1 > INT32_MAX)
    throw FormatError("gs.sol: hands section size");
  return {int(n0), int(n1)};
}

void verify_omaha_hands(const FileInfo& fi, const std::array<HandSet, 2>& hands) {
  const SectionRef* s = fi.find("hands");
  if (!s) throw FormatError("gs.sol: missing required section hands");
  const OmahaHandsData hd = parse_omaha_hands(read_section(fi, *s), HandSpace(hands[0].k).size());
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = hands[size_t(p)];
    bool same = hd.ids[size_t(p)] == h.ids && hd.weights[size_t(p)].size() == h.weights.size();
    for (size_t i = 0; same && i < h.weights.size(); ++i)
      same = std::memcmp(&hd.weights[size_t(p)][i], &h.weights[i], sizeof(float)) == 0;
    if (!same) throw FormatError("gs.sol: hands section does not match the stored spot's ranges");
  }
}

void verify_omaha_boards(const FileInfo& fi, const OmahaSolver& s) {
  if (s.tree().config().initial_street == Street::kRiver) return;
  const SectionRef* bs = fi.find("boards");
  if (!bs) throw FormatError("gs.sol: missing required section boards");
  const std::string stored = read_section(fi, *bs);
  if (const json::Value* bf = fi.header["layout"].find("boards_fingerprint");
      bf && bf->is_string() && bf->as_string() != fingerprint(stored))
    throw FormatError("gs.sol: boards section does not match its fingerprint");
  if (omaha_boards_section(s) != stored)
    throw FormatError("gs.sol: board instances differ from the solver's (an engine change)");
}

void load_omaha_strategies(const FileInfo& fi, OmahaSolver& s) {
  const bool rivers = omaha_rivers_stored(fi);
  for (Street street : {Street::kFlop, Street::kTurn, Street::kRiver}) {
    const std::string name = std::string("strategy/") + sname(street);
    const SectionRef* sec = fi.find(name);
    const std::vector<uint32_t> nodes = street_decisions(s.tree(), street);
    const bool expected = !nodes.empty() && (rivers || street != Street::kRiver);
    if (!expected) {
      if (sec) throw FormatError("gs.sol: unexpected section " + name);
      continue;
    }
    if (!sec) throw FormatError("gs.sol: missing required section " + name);
    const uint64_t nb = uint64_t(s.num_boards(street));
    const RecordSizes sizes(s, street, nodes);
    std::vector<float> st;
    read_chunked(
        fi, *sec, 1, uint64_t(nodes.size()) * nb, [&](uint64_t r) { return size_t(sizes.bytes(r)); },
        [&](uint64_t r, const char* p) {
          const uint32_t node = nodes[size_t(r / nb)];
          const int b = int(r % nb);
          const TreeNode& n = s.tree().node(node);
          const int k = n.num_children;
          const HandSet& hands = s.hands(n.player);
          const int nh = hands.size();
          const CardMask bm = instance_mask(s, street, b);
          st.assign(size_t(k) * size_t(nh), 1.0f / float(k));
          for (int h = 0; h < nh; ++h) {
            if (hands.masks[size_t(h)] & bm) continue;
            uint32_t sum = 0;
            for (int a = 0; a + 1 < k; ++a, p += 2) {
              uint16_t x;
              std::memcpy(&x, p, 2);
              sum += x;
              st[size_t(a) * size_t(nh) + size_t(h)] = float(double(x) / 65535.0);
            }
            if (sum > 65535u) throw FormatError("gs.sol: strategy record sums above 1 in " + name);
            st[size_t(k - 1) * size_t(nh) + size_t(h)] = float(double(65535u - sum) / 65535.0);
          }
          s.set_average_strategy(NodeRef{node, b}, st.data());
        });
  }
}

}  // namespace gs::solfile
