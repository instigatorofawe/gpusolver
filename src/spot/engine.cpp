// HU engine registry entry, engine options (engine_json, D37) and estimate() (E4; gui.md §2.3 tree block).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/tree_layout.hpp"
#include "spot/json.hpp"
#include "spot/spot.hpp"

namespace gs::spot {

HuEngineOptions parse_engine_json(const std::string& engine_json) {
  HuEngineOptions o;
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
    if (it.key() == "backend") {
      if (!it->is_string() || (*it != "hybrid" && *it != "cpu"))
        throw std::invalid_argument("engine options: backend must be \"hybrid\" or \"cpu\"");
      o.backend = *it;
      o.backend_given = true;
    } else if (it.key() == "isomorphism") {
      if (!it->is_boolean()) throw std::invalid_argument("engine options: isomorphism must be true or false");
      o.isomorphism = *it;
    } else if (it.key() == "derived_from") {
      // MC11: provenance only (HuBackend records it); the solve does not depend on it.
      if (!it->is_object()) throw std::invalid_argument("engine options: derived_from must be an object");
    } else {
      throw std::invalid_argument("engine options: unknown member \"" + it.key() + "\"");
    }
  }
  return o;
}

std::string hu_variant_message(Variant v) {
  return "the HU engine (hu_postflop) solves \"nlhe\" only; a \"" + std::string(variant_name(v)) +
         "\" spot solves on hu_postflop_omaha";
}

api::EngineInfo hu_engine_info() {
  api::EngineInfo e;
  e.id = kHuEngineId;
  e.name = "Heads-up postflop (CFR)";
  e.version = "0.1.0";
  e.caps.tree_editing = true;  // E8: tree.edits applied by ActionTree; describe_tree / spot_outline
  e.caps.save_modes = (1u << uint32_t(api::SaveMode::kStandard)) | (1u << uint32_t(api::SaveMode::kFull)) |
                      (1u << uint32_t(api::SaveMode::kLean));
  e.caps.limits = {"nl", "pl"};  // PL3: pot-limit hold'em (variants: the default, nlhe)
  e.metrics = {{"exploitability_pct", "Exploitability", "% pot", true},
               {"exploitability_chips", "Exploitability", "chips", true},
               {"ev_seat0", "EV seat 0", "chips", false},
               {"ev_seat1", "EV seat 1", "chips", false},
               {"mes_seat0", "MES seat 0", "chips", false},
               {"mes_seat1", "MES seat 1", "chips", false}};
  e.primary_metric = "exploitability_pct";
  e.options_schema_json =
      R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{)"
      R"("backend":{"enum":["hybrid","cpu"],"default":"hybrid"},"isomorphism":{"type":"boolean","default":true},)"
      // MC11: where a projected spot came from (gsol_format.md §3.1); recorded in provenance, not used by the solve.
      R"("derived_from":{"type":"object"}},)"
      R"("additionalProperties":false})";
  return e;
}

std::array<int64_t, kNumStreets> board_counts(Street initial, const std::vector<Card>& board,
                                              const std::array<PrivateHands, 2>& ph, bool iso) {
  std::array<int64_t, kNumStreets> b{0, 0, 0};
  const int st = street_index(initial);
  b[st] = 1;
  if (st == 2) return b;
  const std::array<std::vector<Hole>, 2> hands{ph[0].hands, ph[1].hands};
  const std::array<std::vector<float>, 2> weights{ph[0].weights, ph[1].weights};
  const int root = int(board.size());
  const ChanceOutcomes first = next_card_outcomes(board, hands, weights, iso, root);
  b[st + 1] = int64_t(first.dealt.size());
  if (st == 0) {
    for (Card t : first.dealt) {
      std::vector<Card> bd = board;
      bd.push_back(t);
      b[2] += int64_t(next_card_outcomes(bd, hands, weights, iso, root).dealt.size());
    }
  }
  return b;
}

std::array<int64_t, kNumStreets> board_counts(const HuSpot& s, bool iso) {
  return board_counts(s.tree.initial_street, s.board, s.hands, iso);
}

// The CPU / hybrid engines' arena layout (CpuEngine::layout_options, src/core/solver_cpu.cpp). The test
// spot_estimate_matches_cpu_arena keeps the two in step.
LayoutOptions engine_layout(bool iso) {
  LayoutOptions l;
  l.chunk_size = 0;
  l.scratch_ring = 0;
  l.use_isomorphism = iso;
  l.terminal_lanes = 1;
  l.river_scratch = false;
  return l;
}

uint64_t arena_bytes(const HuSpot& s, bool iso) {
  const ActionTree tree(s.tree);
  return arena_bytes(tree, s.board, s.hands, iso);
}

uint64_t arena_bytes(const ActionTree& tree, const std::vector<Card>& board,
                     const std::array<PrivateHands, 2>& hands, bool iso) {
  const MemoryEstimate m =
      estimate_memory(tree, {hands[0].size(), hands[1].size()},
                      board_counts(tree.config().initial_street, board, hands, iso), engine_layout(iso));
  return m.total_bytes;
}

uint64_t available_memory_bytes() { return platform::available_memory_bytes(); }

api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& opts) {
  return estimate(spot_json, opts, gpu_limits());
}

api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& opts, const GpuLimits& gpu) {
  api::Estimate est;
  if (opts.engine_id != kHuEngineId) {
    est.status = {api::Code::kNotFound, "unknown engine id: " + opts.engine_id, ""};
    return est;
  }
  HuEngineOptions eo;
  try {
    eo = parse_engine_json(opts.engine_json);
  } catch (const std::invalid_argument& e) {
    est.status = {api::Code::kInvalidArgument, e.what(), ""};
    return est;
  }
  CheckResult r = check(spot_json);
  if (const api::Diagnostic* e = r.first_error()) {
    est.status = {api::Code::kInvalidArgument, e->message, e->pointer};
    if (r.tree_too_large) {  // the RAM check still answers: it cannot fit (estimate is never built)
      est.bytes_available = available_memory_bytes();
      est.fits_ram = false;
      est.warnings.push_back(e->message);
    }
    return est;
  }
  const HuSpot& s = *r.hu;
  if (s.variant != Variant::kNlhe) {  // PL4b: each engine checks the variant (plo.md §2.3)
    est.status = {api::Code::kInvalidArgument, hu_variant_message(s.variant), "/game/variant"};
    return est;
  }
  const ActionTree tree(s.tree);  // the only build: check() counted the nodes without storing them
  const auto boards = board_counts(s, eo.isomorphism);
  for (int st = street_index(s.tree.initial_street); st < kNumStreets; ++st)
    est.streets.push_back({api::Street(st + 1), tree.count(Street(st), NodeKind::kDecision), boards[st]});
  const MemoryEstimate m =
      estimate_memory(tree, {s.hands[0].size(), s.hands[1].size()}, boards, engine_layout(eo.isomorphism));
  est.bytes = m.total_bytes;
  est.bytes_available = available_memory_bytes();
  // gui.md §2.3: red when the arena needs more than 70% of the available memory.
  est.fits_ram = double(est.bytes) <= 0.7 * double(est.bytes_available);
  auto gib = [](uint64_t b) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f GB", double(b) / 1e9);
    return std::string(buf);
  };
  if (!est.fits_ram)
    est.warnings.push_back("memory " + gib(est.bytes) + " is more than 70% of the available " +
                           gib(est.bytes_available));
  // The hybrid backend (eng_followups.md §1, §2): which device, how much of the river it takes, and the
  // automatic rule when the options leave the backend open.
  const bool river_root = s.tree.initial_street == Street::kRiver;
  const bool fits_gpu = !gpu.device.empty() &&
                        (gpu.resident || (gpu.max_buffer_bytes > 0 && est.bytes <= gpu.max_buffer_bytes));
  bool gpu_used = false;
  json gpu_j = nullptr;
  if (eo.backend == "hybrid") {
    const AutoBackend ab = eo.backend_given ? AutoBackend{}
                                            : auto_backend(est.bytes, {s.hands[0].size(), s.hands[1].size()},
                                                           platform::last_level_cache_bytes(), gpu);
    if (gpu.device.empty()) {
      est.warnings.push_back("hybrid unavailable: no GPU device (the cpu backend will be used)");
    } else if (!fits_gpu) {
      est.warnings.push_back("hybrid unavailable: the arena (" + gib(est.bytes) +
                             ") exceeds the GPU buffer limit (" + gib(gpu.max_buffer_bytes) + ")");
    } else if (river_root) {
      est.warnings.push_back("river-root spot: hybrid runs CPU-only");
    } else if (!ab.hybrid) {
      est.warnings.push_back("automatic backend: cpu (" + ab.reason + ")");
    } else if (gpu.resident) {
      // Device memory: the default fraction, capped by what fits the free memory (as at Build; the free
      // memory may change until then).
      const HybridPlan hp = plan_resident_hybrid(tree, {s.hands[0].size(), s.hands[1].size()}, boards, gpu,
                                                 gpu.memory_available, gpu.default_fraction);
      gpu_used = hp.fits;
      gpu_j = {{"fraction", hp.fraction},
               {"boards", hp.gpu_boards},
               {"device_bytes", hp.device_bytes},
               {"host_pinned_bytes", hp.host_pinned_bytes},
               {"memory_available", gpu.memory_available},
               {"host_bytes", est.bytes + hp.host_pinned_bytes}};
      if (!hp.fits && hp.limited_by_budget)
        est.warnings.push_back("hybrid unavailable: the free GPU memory (" + gib(gpu.memory_available) +
                               ") holds no river board (the cpu backend will be used)");
      else if (!hp.fits)
        est.warnings.push_back(
            "hybrid: the GPU share rounds to no river board (the cpu backend will be used)");
      else if (hp.limited_by_budget)
        est.warnings.push_back("GPU memory: " + std::to_string(int(std::lround(100 * hp.fraction))) +
                               "% of the river boards on the GPU (" + gib(hp.device_bytes) + " of " +
                               gib(gpu.memory_available) + " free)");
    } else {
      gpu_used = true;
      gpu_j = {{"fraction", gpu.default_fraction}};
    }
  }
  json d = {{"backend", eo.backend},
            {"isomorphism", eo.isomorphism},
            {"arena_bytes", est.bytes},
            {"gpu_device", gpu.device},
            {"gpu_resident", gpu.resident},
            {"gpu_max_buffer", gpu.max_buffer_bytes},
            {"fits_gpu", fits_gpu},
            {"gpu_used", gpu_used},
            {"gpu", gpu_j},
            {"hands", json::array({s.hands[0].size(), s.hands[1].size()})},
            {"template_nodes", tree.size()},
            {"spot_key", r.spot_key}};
  est.details_json = canonical(d);
  return est;
}

}  // namespace gs::spot
