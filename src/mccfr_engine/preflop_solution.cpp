// gs.sol/2 "nlhe_preflop" files (MC6): see preflop_solution.hpp.
#include "mccfr_engine/preflop_solution.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>

#include "spot/spot.hpp"

namespace gs::mccfr_engine {

namespace json = solfile::json;
using solfile::FormatError;

namespace {

constexpr size_t kHoldemClasses = 169;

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

std::string tree_bytes(const rules::PreflopTree& t, size_t classes = kHoldemClasses) {
  const std::vector<uint8_t> b = classes == kHoldemClasses ? rules::tree_v2_bytes(t) : rules::tree_v2_bytes(t, uint32_t(classes));
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

const char* kStreetSection[3] = {"strategy/flop/buckets", "strategy/turn/buckets", "strategy/river/buckets"};

// Postflop decisions of street slot s, public ids in node-id order (= per root, per template node).
std::vector<uint32_t> post_decisions(const mccfr::nlhe::PreflopGame& g, int slot) {
  std::vector<uint32_t> out;
  const mccfr::PublicTree& pt = g.tree();
  for (uint32_t i = g.preflop_nodes(); i < pt.size(); ++i)
    if (pt.nodes[i].kind == mccfr::NodeKind::kDecision && g.street_slot(i) == slot) out.push_back(i);
  return out;
}
std::vector<uint32_t> all_decisions(const mccfr::PublicTree& pt) {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < pt.size(); ++i)
    if (pt.nodes[i].kind == mccfr::NodeKind::kDecision) out.push_back(i);
  return out;
}

void put_u32(std::string& b, uint32_t v) { b.append(reinterpret_cast<const char*>(&v), 4); }
void put_u64(std::string& b, uint64_t v) { b.append(reinterpret_cast<const char*>(&v), 8); }
void put_u8(std::string& b, uint32_t v) { b.push_back(char(uint8_t(v))); }

std::vector<solfile::ContainerSection> sections(const PreflopSaveInput& in, json::Value& header) {
  if (!in.tree) throw std::invalid_argument("gs.sol: no tree");
  const rules::PreflopTree& t = *in.tree;
  const size_t K = in.classes;  // PL8: the variant's preflop classes (169 for hold'em)
  if (K == 0) throw std::invalid_argument("gs.sol: no classes");
  const auto& dec = decisions(t);
  if (in.profile.size() != K * size_t(t.counts().actions)) throw std::invalid_argument("gs.sol: profile size");
  const BlueprintSaveInput* bp = in.save_mode == "preflop_only" ? nullptr : in.blueprint;
  if (bp && (!bp->game || !bp->game->has_postflop() || !(bp->policy || in.raw_postflop)))
    throw std::invalid_argument("gs.sol: a blueprint save needs its game and postflop strategy");
  std::vector<solfile::ContainerSection> secs;
  secs.push_back({"tree/v2", "raw", "", bp ? blueprint_tree_bytes(*bp->game) : tree_bytes(t, K), true});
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
  if (bp) {
    const mccfr::nlhe::PreflopGame& g = *bp->game;
    for (int slot = 0; slot < 3; ++slot) {
      if (in.raw_postflop) {
        secs.push_back({kStreetSection[slot], "chunked", "", (*in.raw_postflop)[size_t(slot)], true});
        continue;
      }
      const std::vector<uint32_t> nodes = post_decisions(g, slot);
      const uint32_t B = g.buckets()->buckets(slot);
      secs.push_back({kStreetSection[slot], "chunked", "",
                      solfile::chunked_section(kChunkKindF32Strategy, nodes.size(),
                                               [&](uint64_t i, std::string& out) {
                                                 const uint32_t node = nodes[i];
                                                 const uint32_t k = g.tree().nodes[node].num_children;
                                                 double row[mccfr::kMaxActions];
                                                 out.reserve(size_t(B) * (k - 1) * 4);
                                                 for (uint32_t b = 0; b < B; ++b) {
                                                   bp->policy->row(node, b, row);
                                                   for (uint32_t a = 0; a + 1 < k; ++a) put_f32(out, float(row[a]));
                                                 }
                                               }),
                      true});
    }
  }
  secs.push_back({"summary/root", "json", "", json::canonical(json::parse(in.summary_root_json)), true});
  if (!in.summary_preflop_json.empty())
    secs.push_back({"summary/preflop", "json", "", json::canonical(json::parse(in.summary_preflop_json)), false});
  // MC18: the gs.locks/1 document in effect (normalized by the backend, stored as is: gsol_format.md §4.6).
  if (!in.locks_json.empty()) secs.push_back({"locks", "json", "", in.locks_json, false});
  if (in.save_mode == "full" && bp && !(in.raw_regrets && in.raw_averages)) {
    if (!bp->regrets || !bp->averages) throw std::invalid_argument("gs.sol: a Full blueprint save needs the store");
    const mccfr::PublicTree& pt = bp->game->tree();
    const std::vector<uint32_t> all = all_decisions(pt);
    secs.push_back({"state/regrets", "chunked", "",
                    solfile::chunked_section(
                        solfile::kChunkKindState, all.size(),
                        [&](uint64_t i, std::string& out) {
                          const mccfr::PublicNode& n = pt.nodes[all[i]];
                          for (uint32_t c = 0; c < n.num_classes; ++c) {
                            const float* r = bp->regrets(all[i], c);
                            out.append(reinterpret_cast<const char*>(r), 4 * size_t(n.num_children));
                          }
                        },
                        solfile::kZstdLevelState, true),
                    false});
    secs.push_back({"state/averages", "chunked", "",
                    solfile::chunked_section(
                        kChunkKindF64State, all.size(),
                        [&](uint64_t i, std::string& out) {
                          const mccfr::PublicNode& n = pt.nodes[all[i]];
                          for (uint32_t c = 0; c < n.num_classes; ++c) {
                            const double* a = bp->averages(all[i], c);
                            out.append(reinterpret_cast<const char*>(a), 8 * size_t(n.num_children));
                          }
                        },
                        solfile::kZstdLevelState, true),
                    false});
  } else if (in.save_mode == "full") {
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
  h.set("game", json::Value::string(!in.game.empty() ? in.game : bp ? kGameNlheBlueprint : kGameNlhePreflop));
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
  tree.set("nodes", json::Value::number(double(bp ? bp->game->tree().size() : t.size())));
  tree.set("section", json::Value::string("tree/v2"));
  h.set("tree", tree);
  json::Value layout = json::Value::object();
  layout.set("classes", json::Value::number(double(K)));
  layout.set("quant", json::Value::string("f32"));
  // PL8 (plo.md §6.1): non-hold'em files name their hand space; hold'em files keep today's bytes.
  if (!in.hand_space_json.empty()) layout.set("hand_space", json::parse(in.hand_space_json));
  if (bp) {
    json::Value b = json::Value::object();
    const char* names[3] = {"flop", "turn", "river"};
    for (int slot = 0; slot < 3; ++slot) b.set(names[slot], json::Value::number(double(bp->game->buckets()->buckets(slot))));
    layout.set("buckets", b);
    h.set("abstraction", json::parse(bp->abstraction_json));
  }
  h.set("layout", layout);
  if (in.save_mode == "full") {
    if (in.state_json.empty()) throw std::invalid_argument("gs.sol: a Full save needs the state");
    h.set("state", json::parse(in.state_json));
  }
  header = std::move(h);
  return secs;
}

}  // namespace

std::optional<Variant> variant_of_preflop_game(const std::string& game) {
  for (const Variant v : {Variant::kPlo4, Variant::kPlo5, Variant::kPlo6})
    if (game == preflop_game_name(v)) return v;
  return std::nullopt;
}

std::string preflop_game_name(Variant v) {
  return v == Variant::kNlhe ? std::string(kGameNlhePreflop) : std::string(variant_name(v)) + "_preflop";
}

std::string hand_space_json(Variant v) {
  if (v == Variant::kNlhe) return {};
  json::Value o = json::Value::object();
  o.set("variant", json::Value::string(std::string(variant_name(v))));
  o.set("cards", json::Value::number(double(hole_cards(v))));
  o.set("count", json::Value::number(double(mccfr::variant::hand_count(v))));
  o.set("order", json::Value::string("colex"));
  return json::canonical(o);
}

std::string blueprint_tree_bytes(const mccfr::nlhe::PreflopGame& g) {
  const rules::PreflopTree& t = g.rules_tree();
  std::string b = tree_bytes(t);
  const mccfr::nlhe::Blueprint* bp = g.blueprint();
  if (!bp) return b;
  const int n = t.seats();
  const size_t record = 32 + 4 * size_t(n);
  const uint32_t total = bp->total_nodes();
  std::memcpy(b.data(), &total, 4);
  for (const mccfr::nlhe::PostflopRoot& r : bp->roots()) {
    char* rec = b.data() + 12 + record * size_t(r.pre);
    rec[4] = 1;                          // kind: chance (the flop, with postflop below)
    rec[8] = 1;                          // one child: the template's root
    rec[10] = char(uint8_t(rec[10]) | 2);  // flags bit 1: three cards per deal
  }
  std::array<uint64_t, 3> values{};  // per street section
  for (int ri = 0; ri < int(bp->roots().size()); ++ri) {
    const mccfr::nlhe::PostflopRoot& r = bp->root(ri);
    const spot::MultiwayTree& at = bp->mw_tree_of(ri);  // MC14: heads-up templates are the ActionTree's nodes
    const auto pre_commit = t.commit(r.pre);
    std::vector<uint8_t> child_index(at.size(), 0);
    for (uint32_t i = 0; i < at.size(); ++i) {
      const auto ch = at.children(i);
      for (size_t a = 0; a < ch.size(); ++a) child_index[ch[a]] = uint8_t(a);
    }
    for (uint32_t i = 0; i < at.size(); ++i) {
      const spot::MwNode& tn = at.node(i);
      put_u32(b, tn.parent < 0 ? uint32_t(r.pre) : r.first + uint32_t(tn.parent));
      put_u8(b, uint32_t(tn.kind));  // ActionTree kinds: 0 decision, 1 chance, 2 fold, 3 showdown
      put_u8(b, uint32_t(street_index(tn.street) + 1));
      // A showdown carries its live count (heads-up 2; three-way 2 or 3 after a postflop fold).
      put_u8(b, tn.kind == gs::NodeKind::kDecision   ? uint32_t(r.seat[tn.player])
                : tn.kind == gs::NodeKind::kShowdown ? uint32_t(r.players - std::popcount(unsigned(tn.folded)))
                                                     : 0xFFu);
      put_u8(b, uint32_t(tn.action.kind));
      put_u8(b, tn.num_children);
      put_u8(b, tn.parent < 0 ? 0u : child_index[i]);
      put_u8(b, tn.runout ? 1u : 0u);
      put_u8(b, 0);
      // Chips, as the preflop records: the template's amounts are engine units (blueprint.hpp), x chip_unit.
      put_u32(b, uint32_t(int32_t(bp->to_chips(tn.action.amount))));
      put_u32(b, uint32_t(int32_t(bp->pot_chips(ri, i, /*contested=*/true))));
      put_u32(b, 0);
      if (tn.kind == gs::NodeKind::kDecision) {
        const int slot = street_index(tn.street);
        put_u64(b, values[size_t(slot)]);
        values[size_t(slot)] += uint64_t(g.buckets()->buckets(slot)) * uint64_t(tn.num_children - 1);
      } else {
        put_u64(b, 0);
      }
      for (int s = 0; s < n; ++s) {
        int64_t c = pre_commit[size_t(s)];
        if (const int k = r.player_of(s); k >= 0) c += bp->to_chips(tn.commit[size_t(k)]);
        put_u32(b, uint32_t(int32_t(c)));
      }
    }
  }
  return b;
}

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
    return n == "tree/v2" || n == "strategy/preflop" || n == "summary/root" || n == kStreetSection[0] ||
           n == kStreetSection[1] || n == kStreetSection[2];
  });
  const json::Value& h = f.info.header;
  try {
    const std::string game = h["game"].as_string("game");
    f.game = game;
    const std::optional<Variant> pv = variant_of_preflop_game(game);
    if (game != kGameNlhePreflop && game != kGameNlheBlueprint && !pv)
      throw FormatError("gs.sol: not an nlhe_preflop, nlhe_blueprint or plo*_preflop solution (game " + game + ")");
    f.blueprint = game == kGameNlheBlueprint;
    if (pv) {
      // PL8 (plo.md §6.1): the variant's class count and hand space.
      f.classes = mccfr::variant::preflop_class_count(*pv);
      const json::Value* hs = h["layout"].find("hand_space");
      if (!hs || !hs->is_object()) throw FormatError("gs.sol: layout.hand_space missing");
      f.hand_space_json = json::canonical(*hs);
      if (f.hand_space_json != hand_space_json(*pv)) throw FormatError("gs.sol: layout.hand_space does not match " + game);
    }
    if (f.blueprint) {
      const json::Value& ab = h["abstraction"];
      f.abstraction_json = json::canonical(ab);
      f.abstraction_fingerprint = ab["fingerprint"].as_string("abstraction.fingerprint");
      if (const json::Value* fh = ab.find("file_hint"); fh && fh->is_string()) f.abstraction_file_hint = fh->as_string();
      const char* names[3] = {"flop", "turn", "river"};
      for (int slot = 0; slot < 3; ++slot) {
        const int64_t B = h["layout"]["buckets"][names[slot]].as_int("layout.buckets");
        if (B < 1 || B > 65535) throw FormatError("gs.sol: layout.buckets out of range");
        f.buckets[size_t(slot)] = uint32_t(B);
      }
    }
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
    if (h["layout"]["classes"].as_int("layout.classes") != int64_t(f.classes)) throw FormatError("gs.sol: layout.classes");
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: bad header: ") + e.what());
  }
  for (const char* r : {"tree/v2", "strategy/preflop", "summary/root"})
    if (!f.info.find(r)) throw FormatError(std::string("gs.sol: missing required section ") + r);
  if (f.blueprint)
    for (const char* r : kStreetSection)
      if (!f.info.find(r)) throw FormatError(std::string("gs.sol: missing required section ") + r);
  if (f.save_mode == "full" && (!f.info.find("state/regrets") || !f.info.find("state/averages") || f.state_json.empty()))
    throw FormatError("gs.sol: a Full save without its state");
  f.summary_root_json = solfile::read_section(f.info, *f.info.find("summary/root"));
  if (const solfile::SectionRef* s = f.info.find("summary/preflop")) f.summary_preflop_json = solfile::read_section(f.info, *s);
  if (const solfile::SectionRef* s = f.info.find("locks")) f.locks_json = solfile::read_section(f.info, *s);
  return f;
}

void verify_tree(const PreflopFile& f, const rules::PreflopTree& tree) {
  const std::string stored = solfile::read_section(f.info, *f.info.find("tree/v2"));
  const std::string mine = tree_bytes(tree, f.classes);
  const std::string fp = f.info.header["tree"]["fingerprint"].as_string("tree.fingerprint");
  if (stored != mine || solfile::fingerprint(stored) != fp)
    throw FormatError("gs.sol: the stored tree/v2 differs from the tree of the stored spot");
  if (rules_fingerprint(f.spot_json) != f.rules_fingerprint)
    throw FormatError("gs.sol: rules_fingerprint does not match the stored spot");
}

std::vector<double> read_profile(const PreflopFile& f, const rules::PreflopTree& t) {
  const auto& dec = decisions(t);
  const size_t K = f.classes;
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
  const size_t K = f.classes;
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

void verify_blueprint_tree(const PreflopFile& f, const mccfr::nlhe::PreflopGame& game) {
  const std::string stored = solfile::read_section(f.info, *f.info.find("tree/v2"));
  const std::string mine = blueprint_tree_bytes(game);
  const std::string fp = f.info.header["tree"]["fingerprint"].as_string("tree.fingerprint");
  if (stored != mine || solfile::fingerprint(stored) != fp) {
    std::string msg = "gs.sol: the stored tree/v2 differs from the blueprint tree of the stored spot";
    // Blueprints saved before the chip-unit fix (mc11c.md 10.9.6) held engine units (chips / chip_unit) in
    // their postflop records; with a chip unit other than 1 they no longer match the rebuilt tree
    // (gsol_format.md 8.2).
    const mccfr::nlhe::Blueprint* bp = game.blueprint();
    if (bp && bp->chip_unit() != 1)
      msg += " (chip_unit " + std::to_string(bp->chip_unit()) +
             ": a blueprint saved before the chip-unit fix stored its postflop amounts in engine units; "
             "solve the spot again)";
    throw FormatError(msg);
  }
  if (rules_fingerprint(f.spot_json) != f.rules_fingerprint)
    throw FormatError("gs.sol: rules_fingerprint does not match the stored spot");
}

void read_state(const PreflopFile& f, const mccfr::PublicTree& pt, std::vector<float>& regrets,
                std::vector<double>& averages) {
  const std::vector<uint32_t> all = all_decisions(pt);
  std::vector<uint64_t> off(all.size() + 1, 0);
  for (size_t i = 0; i < all.size(); ++i)
    off[i + 1] = off[i] + uint64_t(pt.nodes[all[i]].num_classes) * pt.nodes[all[i]].num_children;
  regrets.assign(size_t(off.back()), 0.f);
  averages.assign(size_t(off.back()), 0.0);
  const solfile::SectionRef* r = f.info.find("state/regrets");
  const solfile::SectionRef* a = f.info.find("state/averages");
  if (!r || !a) throw FormatError("gs.sol: no state sections (not a Full save)");
  solfile::read_chunked(
      f.info, *r, solfile::kChunkKindState, all.size(), [&](uint64_t i) { return size_t(off[i + 1] - off[i]) * 4; },
      [&](uint64_t i, const char* bytes) {
        std::memcpy(regrets.data() + off[i], bytes, size_t(off[i + 1] - off[i]) * 4);
      },
      true);
  solfile::read_chunked(
      f.info, *a, kChunkKindF64State, all.size(), [&](uint64_t i) { return size_t(off[i + 1] - off[i]) * 8; },
      [&](uint64_t i, const char* bytes) {
        std::memcpy(averages.data() + off[i], bytes, size_t(off[i + 1] - off[i]) * 8);
      },
      true);
}

FilePostflopPolicy::FilePostflopPolicy(const PreflopFile& f, const mccfr::nlhe::PreflopGame& g)
    : n_pre_(g.preflop_nodes()) {
  const mccfr::PublicTree& pt = g.tree();
  const size_t n_post = pt.size() - n_pre_;
  offset_.assign(n_post, 0);
  k_.assign(n_post, 0);
  slot_.assign(n_post, 0);
  for (int slot = 0; slot < 3; ++slot) {
    const std::vector<uint32_t> nodes = post_decisions(g, slot);
    const uint32_t B = g.buckets()->buckets(slot);
    if (B != f.buckets[size_t(slot)]) throw FormatError("gs.sol: layout.buckets differ from the abstraction's");
    uint64_t total = 0;
    for (uint32_t node : nodes) {
      offset_[node - n_pre_] = total;
      k_[node - n_pre_] = uint8_t(pt.nodes[node].num_children);
      slot_[node - n_pre_] = uint8_t(slot);
      total += uint64_t(B) * (pt.nodes[node].num_children - 1);
    }
    std::vector<float>& v = values_[size_t(slot)];
    v.assign(size_t(total), 0.f);
    const solfile::SectionRef* s = f.info.find(kStreetSection[slot]);
    if (!s) throw FormatError(std::string("gs.sol: missing required section ") + kStreetSection[slot]);
    solfile::read_chunked(
        f.info, *s, kChunkKindF32Strategy, nodes.size(),
        [&](uint64_t i) { return size_t(B) * (pt.nodes[nodes[i]].num_children - 1) * 4; },
        [&](uint64_t i, const char* bytes) {
          const size_t len = size_t(B) * (pt.nodes[nodes[i]].num_children - 1);
          float* dst = v.data() + offset_[nodes[i] - n_pre_];
          std::memcpy(dst, bytes, len * 4);
          for (size_t j = 0; j < len; ++j)
            if (!(dst[j] >= 0.f && dst[j] <= 1.0001f))
              throw FormatError(std::string("gs.sol: ") + kStreetSection[slot] + " probability out of range");
        });
  }
}

void FilePostflopPolicy::row(uint32_t node, uint32_t bucket, double* out) const {
  const size_t j = node - n_pre_;
  const uint32_t k = k_[j];
  const float* v = values_[slot_[j]].data() + offset_[j] + size_t(bucket) * (k - 1);
  double sum = 0;
  for (uint32_t a = 0; a + 1 < k; ++a) {
    out[a] = double(v[a]);
    sum += out[a];
  }
  out[k - 1] = std::max(0.0, 1.0 - sum);
}

uint64_t FilePostflopPolicy::bytes() const {
  uint64_t b = 0;
  for (const auto& v : values_) b += v.size() * 4;
  return b + offset_.size() * 10;
}

std::string raw_section(const PreflopFile& f, const std::string& name) {
  const solfile::SectionRef* s = f.info.find(name);
  return s ? solfile::read_section(f.info, *s) : std::string();
}

}  // namespace gs::mccfr_engine
