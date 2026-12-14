// PL4b: the exact K-card engine hu_postflop_omaha before anything is built: registry entry, engine options,
// hand counts and hand sets of a checked PLO spot, the memory model and estimate() (docs/design/pl4.md §11.3,
// §11.5).

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdio>
#include <stdexcept>

#include "gpusolver/hand_space.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "spot/json.hpp"
#include "spot/spot.hpp"

namespace gs::spot {

OmahaEngineOptions parse_omaha_engine_json(const std::string& engine_json) {
  OmahaEngineOptions o;
  bool blank = true;
  for (char ch : engine_json) blank = blank && std::isspace(static_cast<unsigned char>(ch));
  if (blank) return o;
  json j;
  try {
    j = json::parse(engine_json);
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("engine options: not JSON: ") + e.what());
  }
  if (!j.is_object()) throw std::invalid_argument("engine options: not a JSON object");
  for (auto it = j.begin(); it != j.end(); ++it) {
    if (it.value().is_null()) continue;
    if (it.key() == "memory_check") {
      if (!it->is_boolean())
        throw std::invalid_argument("engine options: memory_check must be true or false");
      o.memory_check = *it;
    } else if (it.key() == "_test_available_bytes") {
      if (!it->is_number() || !(it->get<double>() > 0))
        throw std::invalid_argument("engine options: _test_available_bytes must be a number > 0");
      o.test_available_bytes = uint64_t(it->get<double>());
    } else {
      throw std::invalid_argument("engine options: unknown member \"" + it.key() + "\"");
    }
  }
  return o;
}

api::EngineInfo omaha_engine_info() {
  api::EngineInfo e;
  e.id = kOmahaEngineId;
  e.name = "Heads-up postflop PLO (exact CFR)";
  e.version = "0.1.0";
  e.caps.exact_values = true;
  e.caps.exploitability = true;
  e.caps.resumable = false;  // PL5: no Full saves (pl5.md §7 decision 1)
  e.caps.isomorphism = false;
  // PL5: Standard (every root) and No rivers (turn and flop roots); a live solution lists its root's.
  e.caps.save_modes = (1u << uint32_t(api::SaveMode::kStandard)) | (1u << uint32_t(api::SaveMode::kNoRivers));
  e.caps.variants = {"plo4", "plo5", "plo6"};
  e.caps.limits = {"nl", "pl"};
  e.caps.hand_tables = true;  // PL6w: Solution::query_hands
  e.metrics = {{"exploitability_pct", "Exploitability", "% pot", true},
               {"exploitability_chips", "Exploitability", "chips", true},
               {"ev_seat0", "EV seat 0", "chips", false},
               {"ev_seat1", "EV seat 1", "chips", false},
               {"mes_seat0", "MES seat 0", "chips", false},
               {"mes_seat1", "MES seat 1", "chips", false}};
  e.primary_metric = "exploitability_pct";
  e.options_schema_json =
      R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{)"
      R"("memory_check":{"type":"boolean","default":true}},)"
      R"("additionalProperties":false})";
  return e;
}

std::string omaha_variant_message() {
  return "the PLO engine (hu_postflop_omaha) solves \"plo4\", \"plo5\" and \"plo6\"; a hold'em spot solves "
         "on "
         "hu_postflop";
}

namespace {

std::string range_ptr(const HuSpot& s, int p) {
  return "/seats/" + std::to_string(s.seat[size_t(p)]) + "/range";
}

PloRangeExpr parse_range(const HuSpot& s, int p) {
  try {
    return PloRangeExpr::parse(s.plo_ranges[size_t(p)], hole_cards(s.variant));
  } catch (const PloRangeError& e) {  // check() accepted the text: not expected
    throw SpotError(range_ptr(s, p), e.what());
  }
}

void require_plo(const HuSpot& s) {
  if (s.variant == Variant::kNlhe) throw SpotError("/game/variant", omaha_variant_message());
}

[[noreturn]] void no_hands(const HuSpot& s, int p, bool matched) {
  throw SpotError(range_ptr(s, p), matched
                                       ? "no hand of the range is left on this board (every hand touches it)"
                                       : "the range matches no hands");
}

}  // namespace

std::array<int, 2> omaha_hand_counts(const HuSpot& s) {
  require_plo(s);
  const CardMask dead = mask_of(s.board);
  std::array<int, 2> n{};
  for (int p = 0; p < 2; ++p) {
    int64_t live = 0, any = 0;
    if (s.plo_range_weights[size_t(p)] && !s.plo_range_weights[size_t(p)]->iso_weights.empty()) {
      const auto& cls_w = s.plo_range_weights[size_t(p)]->iso_weights;
      const HandSpace sp = HandSpace::of(s.variant);
      sp.for_each_live(0, [&](HandIndex, const HoleCards& h) {
        const uint32_t cls = preflop_class(h);
        if (cls < cls_w.size() && cls_w[cls] > 0.0f) {
          ++any;
          live += (h.mask() & dead) == 0;
        }
      });
    } else {
      const PloRangeExpr e = parse_range(s, p);
      e.for_each([&](HandIndex, const HoleCards& h, float) {
        ++any;
        live += (h.mask() & dead) == 0;
      });
    }
    if (live == 0) no_hands(s, p, any > 0);
    n[size_t(p)] = int(live);
  }
  return n;
}

std::array<HandSet, 2> omaha_hand_sets(const HuSpot& s) {
  require_plo(s);
  const int k = hole_cards(s.variant);
  const CardMask dead = mask_of(s.board);
  std::array<HandSet, 2> out;
  for (int p = 0; p < 2; ++p) {
    std::vector<HoleCards> hands;
    std::vector<float> weights;
    int64_t any = 0;
    if (s.plo_range_weights[size_t(p)] && !s.plo_range_weights[size_t(p)]->iso_weights.empty()) {
      const auto& cls_w = s.plo_range_weights[size_t(p)]->iso_weights;
      const HandSpace sp(k);
      sp.for_each_live(0, [&](HandIndex, const HoleCards& h) {
        const uint32_t cls = preflop_class(h);
        if (cls < cls_w.size() && cls_w[cls] > 0.0f) {
          ++any;
          if (h.mask() & dead) return;
          hands.push_back(h);
          weights.push_back(cls_w[cls]);
        }
      });
    } else {
      const PloRangeExpr e = parse_range(s, p);
      e.for_each([&](HandIndex, const HoleCards& h, float w) {
        ++any;
        if (h.mask() & dead) return;
        hands.push_back(h);
        weights.push_back(w);
      });
    }
    if (hands.empty()) no_hands(s, p, any > 0);
    out[size_t(p)] = make_hand_set(k, hands, weights);
  }
  return out;
}

void HandCardCounts::add(CardMask hand) {
  ++n;
  std::array<int, kMaxHandCards> c{};
  int m = 0;
  for (CardMask x = hand; x && m < kMaxHandCards; x &= x - 1) c[size_t(m++)] = std::countr_zero(x);
  for (int i = 0; i < m; ++i) {
    ++one[size_t(c[size_t(i)])];
    for (int j = i + 1; j < m; ++j) ++two[size_t(c[size_t(i)]) * kNumCards + size_t(c[size_t(j)])];
  }
}

int64_t HandCardCounts::present(CardMask dealt) const {
  std::array<int, 2> c{};
  int m = 0;
  for (CardMask x = dealt; x; x &= x - 1) {
    if (m == 2) throw std::invalid_argument("HandCardCounts::present: at most two dealt cards");
    c[size_t(m++)] = std::countr_zero(x);
  }
  if (m == 0) return n;
  if (m == 1) return n - one[size_t(c[0])];
  return n - one[size_t(c[0])] - one[size_t(c[1])] + two[size_t(c[0]) * kNumCards + size_t(c[1])];
}

OmahaSaveBytes omaha_save_bytes(const ActionTree& tree, CardMask root_board,
                                const std::array<HandCardCounts, 2>& counts) {
  // Per street and seat: the present hands summed over the street's board instances (every card dealt, as
  // OmahaSolver instantiates them; a flop root's rivers are ordered (turn, river) pairs) and their maximum.
  const int s0 = street_index(tree.config().initial_street);
  std::array<std::array<uint64_t, 2>, kNumStreets> sum{}, most{};
  for (int p = 0; p < 2; ++p) {
    const HandCardCounts& c = counts[size_t(p)];
    auto note = [&](int st, int64_t v) {
      sum[size_t(st)][size_t(p)] += uint64_t(v);
      most[size_t(st)][size_t(p)] = std::max(most[size_t(st)][size_t(p)], uint64_t(v));
    };
    note(s0, c.n);
    for (int a = 0; a < kNumCards && s0 < 2; ++a) {
      if (root_board & card_bit(Card(a))) continue;
      note(s0 + 1, c.present(card_bit(Card(a))));
      if (s0 == 0)
        for (int b = 0; b < kNumCards; ++b)
          if (b != a && !(root_board & card_bit(Card(b))))
            note(2, c.present(card_bit(Card(a)) | card_bit(Card(b))));
    }
  }
  OmahaSaveBytes out;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    if (n.kind != NodeKind::kDecision) continue;
    const int st = street_index(n.street);
    const uint64_t per = 2 * uint64_t(n.num_children - 1);
    const uint64_t b = per * sum[size_t(st)][n.player];
    out.standard += b;
    if (n.street != Street::kRiver) out.no_rivers += b;
    out.max_record = std::max(out.max_record, per * most[size_t(st)][n.player]);
  }
  return out;
}

std::array<HandCardCounts, 2> omaha_card_counts(const HuSpot& s) {
  require_plo(s);
  const CardMask dead = mask_of(s.board);
  std::array<HandCardCounts, 2> out;
  for (int p = 0; p < 2; ++p) {
    const PloRangeExpr e = parse_range(s, p);
    int64_t any = 0;
    e.for_each([&](HandIndex, const HoleCards& h, float) {
      ++any;
      if (!(h.mask() & dead)) out[size_t(p)].add(h.mask());
    });
    if (out[size_t(p)].n == 0) no_hands(s, p, any > 0);
  }
  return out;
}

OmahaMemoryPlan omaha_memory(const ActionTree& tree, Variant v, std::array<int, 2> num_hands, int threads,
                             uint32_t num_bins) {
  OmahaMemoryPlan m;
  m.solver = OmahaSolver::estimate_memory(tree, num_hands, hole_cards(v), threads, num_bins);
  // HandSet: id 4 + cards 8 + mask 8 + weight 4 bytes; built from vectors of the hands and weights (12 B) and
  // the solver's copy: 3 x 24 B per hand is the peak.
  m.inputs = uint64_t(num_hands[0] + num_hands[1]) * 72;
  return m;
}

uint64_t omaha_available_bytes(const OmahaEngineOptions& o) {
  return o.test_available_bytes > 0 ? o.test_available_bytes : platform::available_memory_bytes();
}

api::Estimate estimate_omaha(const std::string& spot_json, const api::EngineOptions& opts) {
  api::Estimate est;
  OmahaEngineOptions eo;
  try {
    eo = parse_omaha_engine_json(opts.engine_json);
  } catch (const std::invalid_argument& e) {
    est.status = {api::Code::kInvalidArgument, e.what(), "/engine/options"};  // as the preflop engines'
    return est;
  }
  CheckResult r = check(spot_json);
  if (const api::Diagnostic* e = r.first_error()) {
    est.status = {r.legacy ? api::Code::kFormat : api::Code::kInvalidArgument, e->message, e->pointer};
    if (r.tree_too_large) {
      est.bytes_available = omaha_available_bytes(eo);
      est.warnings.push_back(e->message);
    }
    return est;
  }
  const HuSpot& s = *r.hu;
  std::array<int, 2> n{};
  std::array<HandCardCounts, 2> counts;  // PL5: the hand counts and the save sizes from one pass
  try {
    counts = omaha_card_counts(s);
    n = {int(counts[0].n), int(counts[1].n)};
  } catch (const SpotError& e) {
    est.status = {api::Code::kInvalidArgument, e.what(), e.pointer};
    return est;
  }
  const ActionTree tree(s.tree);
  // Boards without isomorphism: every card (as OmahaSolver instantiates them).
  const int s0 = street_index(s.tree.initial_street);
  int64_t boards = 1;
  for (int st = s0; st < kNumStreets; ++st) {
    if (st > s0) boards *= int64_t(kNumCards - (3 + st - 1));
    est.streets.push_back({api::Street(st + 1), tree.count(Street(st), NodeKind::kDecision), boards});
  }
  const OmahaMemoryPlan m = omaha_memory(tree, s.variant, n, opts.threads);
  est.bytes = m.total();
  est.bytes_available = omaha_available_bytes(eo);
  // The hold'em engine's rule (gui.md §2.3).
  est.fits_ram = double(est.bytes) <= 0.7 * double(est.bytes_available);
  auto gib = [](uint64_t b) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f GB", double(b) / 1e9);
    return std::string(buf);
  };
  if (est.bytes > est.bytes_available)
    est.warnings.push_back("memory " + gib(est.bytes) + " is more than the available " +
                           gib(est.bytes_available) +
                           (eo.memory_check ? ": the build will refuse this spot" : ""));
  else if (!est.fits_ram)
    est.warnings.push_back("memory " + gib(est.bytes) + " is more than 70% of the available " +
                           gib(est.bytes_available));
  const int threads =
      std::clamp(opts.threads > 0 ? opts.threads : default_thread_count(), 1,
                 tree.count(NodeKind::kChance) > 0 ? kNumCards - (3 + s0) : OmahaSolver::kRiverMaxThreads);
  json d = {{"variant", std::string(variant_name(s.variant))},
            {"hands", json::array({n[0], n[1]})},
            {"threads", threads},
            {"memory",
             {{"strategies", m.solver.strategies},
              {"workspace", m.solver.workspace},
              {"river_pass", m.solver.river_pass},
              {"scratch", m.solver.scratch},
              {"subsets", m.solver.subsets},
              {"ranks", m.solver.ranks},
              {"inputs", m.inputs}}},
            {"memory_check", eo.memory_check},
            {"template_nodes", tree.size()},
            {"spot_key", r.spot_key}};
  // PL5 (pl5.md §2.3): the raw strategy payload of each save mode (No rivers: turn and flop roots), and the hands
  // section every mode writes uncompressed (a u32 count per seat, a u32 id and an f32 weight per hand).
  {
    const OmahaSaveBytes sb = omaha_save_bytes(tree, mask_of(s.board), counts);
    d["save_bytes"] = {{"standard", sb.standard},
                       {"hands", uint64_t(8) + uint64_t(8) * uint64_t(counts[0].n + counts[1].n)}};
    if (s.tree.initial_street != Street::kRiver) d["save_bytes"]["no_rivers"] = sb.no_rivers;
  }
  est.details_json = canonical(d);
  return est;
}

}  // namespace gs::spot
