// gs.sol/2 "nlhe_preflop" files (MC6): see preflop_solution.hpp.
#include "mccfr_engine/preflop_solution.hpp"

#include <cstring>
#include <stdexcept>

#include "spot/spot.hpp"

namespace gs::mccfr_engine {

namespace json = solfile::json;
using solfile::FormatError;

namespace {

constexpr size_t K = 169;

const std::vector<int32_t>& decisions(const rules::PreflopTree& t) { return t.decision_nodes(); }

void put_f32(std::string& out, float v) {
  char b[4];
  std::memcpy(b, &v, 4);
  out.append(b, 4);
}
void put_f64(std::string& out, double v) {
  char b[8];
  std::memcpy(b, &v, 8);
  out.append(b, 8);
}

std::string tree_bytes(const rules::PreflopTree& t) {
  const std::vector<uint8_t> b = rules::tree_v2_bytes(t);
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

std::vector<solfile::ContainerSection> sections(const PreflopSaveInput& in, json::Value& header) {
  if (!in.tree) throw std::invalid_argument("gs.sol: no tree");
  const rules::PreflopTree& t = *in.tree;
  const auto& dec = decisions(t);
  if (in.profile.size() != K * size_t(t.counts().actions)) throw std::invalid_argument("gs.sol: profile size");
  std::vector<solfile::ContainerSection> secs;
  secs.push_back({"tree/v2", "raw", "", tree_bytes(t), true});
  const std::string tree_fp = solfile::fingerprint(secs.back().bytes);
  secs.push_back({"strategy/preflop", "chunked", "",
                  solfile::chunked_section(kChunkKindF32Strategy, dec.size(),
                                           [&](uint64_t d, std::string& out) {
                                             const size_t k = t.node(dec[d]).num_edges;
                                             const double* row = in.profile.data() +
                                                                 K * size_t(t.action_offset(int32_t(d)));
                                             for (size_t c = 0; c < K; ++c)
                                               for (size_t a = 0; a + 1 < k; ++a) put_f32(out, float(row[c * k + a]));
                                           }),
                  true});
  secs.push_back({"summary/root", "json", "", json::canonical(json::parse(in.summary_root_json)), true});
  if (!in.summary_preflop_json.empty())
    secs.push_back({"summary/preflop", "json", "", json::canonical(json::parse(in.summary_preflop_json)), false});
  if (in.save_mode == "full") {
    if (in.raw_regrets && in.raw_averages) {
      secs.push_back({"state/regrets", "chunked", "", *in.raw_regrets, false});
      secs.push_back({"state/averages", "chunked", "", *in.raw_averages, false});
    } else {
      const uint64_t ia = K * uint64_t(t.counts().actions);
      if (in.regrets.size() != ia || in.averages.size() != ia) throw std::invalid_argument("gs.sol: state size");
      secs.push_back({"state/regrets", "chunked", "",
                      solfile::chunked_section(
                          solfile::kChunkKindState, dec.size(),
                          [&](uint64_t d, std::string& out) {
                            const size_t k = t.node(dec[d]).num_edges;
                            const size_t base = K * size_t(t.action_offset(int32_t(d)));
                            for (size_t j = 0; j < K * k; ++j) put_f32(out, in.regrets[base + j]);
                          },
                          solfile::kZstdLevelState, true),
                      false});
      secs.push_back({"state/averages", "chunked", "",
                      solfile::chunked_section(
                          kChunkKindF64State, dec.size(),
                          [&](uint64_t d, std::string& out) {
                            const size_t k = t.node(dec[d]).num_edges;
                            const size_t base = K * size_t(t.action_offset(int32_t(d)));
                            for (size_t j = 0; j < K * k; ++j) put_f64(out, in.averages[base + j]);
                          },
                          solfile::kZstdLevelState, true),
                      false});
    }
  }

  json::Value h = json::Value::object();
  h.set("schema", json::Value::string(solfile::kSchema));
  h.set("game", json::Value::string(kGameNlhePreflop));
  h.set("seats", json::Value::number(t.seats()));
  h.set("solution_id", json::Value::string(in.solution_id));
  h.set("save_mode", json::Value::string(in.save_mode));
  h.set("spot", json::parse(in.spot_json));
  if (!in.spot_key.empty()) h.set("spot_key", json::Value::string(in.spot_key));
  h.set("rules_fingerprint", json::Value::string(in.rules_fingerprint));
  json::Value prov = json::parse(in.provenance_json.empty() ? "{}" : in.provenance_json);
  if (!prov.is_object()) throw std::invalid_argument("gs.sol: provenance must be a JSON object");
  h.set("provenance", prov);
  json::Value tree = json::Value::object();
  tree.set("fingerprint", json::Value::string(tree_fp));
  tree.set("nodes", json::Value::number(double(t.size())));
  tree.set("section", json::Value::string("tree/v2"));
  h.set("tree", tree);
  json::Value layout = json::Value::object();
  layout.set("classes", json::Value::number(double(K)));
  layout.set("quant", json::Value::string("f32"));
  h.set("layout", layout);
  if (in.save_mode == "full") {
    if (in.state_json.empty()) throw std::invalid_argument("gs.sol: a Full save needs the state");
    h.set("state", json::parse(in.state_json));
  }
  header = std::move(h);
  return secs;
}

}  // namespace

std::string rules_fingerprint(const std::string& normalized_spot_json) {
  const json::Value v = json::parse(normalized_spot_json);
  const json::Value* t = v.is_object() ? v.find("tree") : nullptr;
  return "sha256:" + spot::sha256_hex(t ? json::canonical(*t) : std::string("null"));
}

std::string preflop_bytes(const PreflopSaveInput& in) {
  json::Value h;
  const auto secs = sections(in, h);
  return solfile::container_bytes(std::move(h), secs);
}

api::SaveResult save_preflop(const std::string& file, const PreflopSaveInput& in) {
  try {
    json::Value h;
    const auto secs = sections(in, h);
    return solfile::save_container(file, in.solution_id, h, secs);
  } catch (const std::bad_alloc&) {
    api::SaveResult r;
    r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
    return r;
  } catch (const std::exception& e) {
    api::SaveResult r;
    r.status = {api::Code::kInternal, e.what(), ""};
    return r;
  }
}

PreflopFile read_preflop_header(const std::string& path) {
  PreflopFile f;
  f.info = solfile::read_container(path, [](const std::string& n) {
    return n == "tree/v2" || n == "strategy/preflop" || n == "summary/root";
  });
  const json::Value& h = f.info.header;
  try {
    if (h["game"].as_string("game") != kGameNlhePreflop)
      throw FormatError("gs.sol: not an nlhe_preflop solution (game " + h["game"].as_string("game") + ")");
    f.seats = int(h["seats"].as_int("seats"));
    if (f.seats < 2 || f.seats > rules::kMaxSeats) throw FormatError("gs.sol: seats must be 2 to 10");
    f.save_mode = h["save_mode"].as_string("save_mode");
    if (f.save_mode != "full" && f.save_mode != "standard" && f.save_mode != "preflop_only")
      throw FormatError("gs.sol: unknown save_mode " + f.save_mode);
    f.spot_json = json::canonical(h["spot"]);
    if (const json::Value* k = h.find("spot_key"); k && k->is_string()) f.spot_key = k->as_string();
    f.rules_fingerprint = h["rules_fingerprint"].as_string("rules_fingerprint");
    f.provenance_json = json::canonical(h["provenance"]);
    if (const json::Value* e = h["provenance"].find("engine"); e && e->is_string()) f.engine = e->as_string();
    if (const json::Value* st = h.find("state")) f.state_json = json::canonical(*st);
    if (h["layout"]["quant"].as_string("layout.quant") != "f32") throw FormatError("gs.sol: layout.quant must be f32");
    if (h["layout"]["classes"].as_int("layout.classes") != int64_t(K)) throw FormatError("gs.sol: layout.classes");
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: bad header: ") + e.what());
  }
  for (const char* r : {"tree/v2", "strategy/preflop", "summary/root"})
    if (!f.info.find(r)) throw FormatError(std::string("gs.sol: missing required section ") + r);
  if (f.save_mode == "full" && (!f.info.find("state/regrets") || !f.info.find("state/averages") || f.state_json.empty()))
    throw FormatError("gs.sol: a Full save without its state");
  f.summary_root_json = solfile::read_section(f.info, *f.info.find("summary/root"));
  if (const solfile::SectionRef* s = f.info.find("summary/preflop")) f.summary_preflop_json = solfile::read_section(f.info, *s);
  return f;
}

void verify_tree(const PreflopFile& f, const rules::PreflopTree& tree) {
  const std::string stored = solfile::read_section(f.info, *f.info.find("tree/v2"));
  const std::string mine = tree_bytes(tree);
  const std::string fp = f.info.header["tree"]["fingerprint"].as_string("tree.fingerprint");
  if (stored != mine || solfile::fingerprint(stored) != fp)
    throw FormatError("gs.sol: the stored tree/v2 differs from the tree of the stored spot");
  if (rules_fingerprint(f.spot_json) != f.rules_fingerprint)
    throw FormatError("gs.sol: rules_fingerprint does not match the stored spot");
}

std::vector<double> read_profile(const PreflopFile& f, const rules::PreflopTree& t) {
  const auto& dec = decisions(t);
  std::vector<double> p(K * size_t(t.counts().actions), 0.0);
  solfile::read_chunked(
      f.info, *f.info.find("strategy/preflop"), kChunkKindF32Strategy, dec.size(),
      [&](uint64_t d) { return K * (size_t(t.node(dec[d]).num_edges) - 1) * 4; },
      [&](uint64_t d, const char* bytes) {
        const size_t k = t.node(dec[d]).num_edges;
        double* row = p.data() + K * size_t(t.action_offset(int32_t(d)));
        for (size_t c = 0; c < K; ++c) {
          double sum = 0;
          for (size_t a = 0; a + 1 < k; ++a) {
            float v;
            std::memcpy(&v, bytes + 4 * (c * (k - 1) + a), 4);
            if (!(v >= 0.f && v <= 1.0001f)) throw FormatError("gs.sol: strategy/preflop probability out of range");
            row[c * k + a] = double(v);
            sum += double(v);
          }
          row[c * k + k - 1] = std::max(0.0, 1.0 - sum);
        }
      });
  return p;
}

void read_state(const PreflopFile& f, const rules::PreflopTree& t, std::vector<float>& regrets,
                std::vector<double>& averages) {
  const auto& dec = decisions(t);
  const size_t ia = K * size_t(t.counts().actions);
  regrets.assign(ia, 0.f);
  averages.assign(ia, 0.0);
  const solfile::SectionRef* r = f.info.find("state/regrets");
  const solfile::SectionRef* a = f.info.find("state/averages");
  if (!r || !a) throw FormatError("gs.sol: no state sections (not a Full save)");
  solfile::read_chunked(
      f.info, *r, solfile::kChunkKindState, dec.size(), [&](uint64_t d) { return K * t.node(dec[d]).num_edges * 4; },
      [&](uint64_t d, const char* bytes) {
        std::memcpy(regrets.data() + K * size_t(t.action_offset(int32_t(d))), bytes, K * t.node(dec[d]).num_edges * 4);
      },
      true);
  solfile::read_chunked(
      f.info, *a, kChunkKindF64State, dec.size(), [&](uint64_t d) { return K * t.node(dec[d]).num_edges * 8; },
      [&](uint64_t d, const char* bytes) {
        std::memcpy(averages.data() + K * size_t(t.action_offset(int32_t(d))), bytes, K * t.node(dec[d]).num_edges * 8);
      },
      true);
}

std::string raw_section(const PreflopFile& f, const std::string& name) {
  const solfile::SectionRef* s = f.info.find(name);
  return s ? solfile::read_section(f.info, *s) : std::string();
}

}  // namespace gs::mccfr_engine
