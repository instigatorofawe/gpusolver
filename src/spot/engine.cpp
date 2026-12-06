// HU engine registry entry, engine options (engine_json, D37) and estimate() (E4; gui.md §2.3 tree block).
#include <mach/mach.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/isomorphism.hpp"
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
    } else if (it.key() == "isomorphism") {
      if (!it->is_boolean()) throw std::invalid_argument("engine options: isomorphism must be true or false");
      o.isomorphism = *it;
    } else {
      throw std::invalid_argument("engine options: unknown member \"" + it.key() + "\"");
    }
  }
  return o;
}

api::EngineInfo hu_engine_info() {
  api::EngineInfo e;
  e.id = kHuEngineId;
  e.name = "Heads-up postflop (CFR)";
  e.version = "0.1.0-stub";  // E5 drops "-stub" when it wires the HU backend (C7 fixtures)
  e.caps.save_modes = 1u << uint32_t(api::SaveMode::kStandard);
  e.metrics = {{"exploitability_pct", "Exploitability", "% pot", true},
               {"exploitability_chips", "Exploitability", "chips", true},
               {"ev_seat0", "EV seat 0", "chips", false},
               {"ev_seat1", "EV seat 1", "chips", false},
               {"mes_seat0", "MES seat 0", "chips", false},
               {"mes_seat1", "MES seat 1", "chips", false}};
  e.primary_metric = "exploitability_pct";
  e.options_schema_json =
      R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{)"
      R"("backend":{"enum":["hybrid","cpu"],"default":"hybrid"},"isomorphism":{"type":"boolean","default":true}},)"
      R"("additionalProperties":false})";
  return e;
}

std::array<int64_t, kNumStreets> board_counts(const HuSpot& s, bool iso) {
  std::array<int64_t, kNumStreets> b{0, 0, 0};
  const int st = street_index(s.tree.initial_street);
  b[st] = 1;
  if (st == 2) return b;
  const std::array<std::vector<Hole>, 2> hands{s.hands[0].hands, s.hands[1].hands};
  const std::array<std::vector<float>, 2> weights{s.hands[0].weights, s.hands[1].weights};
  const int root = int(s.board.size());
  const ChanceOutcomes first = next_card_outcomes(s.board, hands, weights, iso, root);
  b[st + 1] = int64_t(first.dealt.size());
  if (st == 0) {
    for (Card t : first.dealt) {
      std::vector<Card> bd = s.board;
      bd.push_back(t);
      b[2] += int64_t(next_card_outcomes(bd, hands, weights, iso, root).dealt.size());
    }
  }
  return b;
}

namespace {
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
}  // namespace

uint64_t arena_bytes(const HuSpot& s, bool iso) {
  const ActionTree tree(s.tree);
  const MemoryEstimate m =
      estimate_memory(tree, {s.hands[0].size(), s.hands[1].size()}, board_counts(s, iso), engine_layout(iso));
  return m.total_bytes;
}

uint64_t available_memory_bytes() {
  vm_statistics64_data_t vm{};
  mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
  vm_size_t page = 0;
  if (host_page_size(mach_host_self(), &page) == KERN_SUCCESS &&
      host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &n) ==
          KERN_SUCCESS)
    return (uint64_t(vm.free_count) + vm.inactive_count + vm.purgeable_count + vm.speculative_count) * page;
  uint64_t mem = 0;
  size_t len = sizeof mem;
  if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) != 0) return 0;
  return mem / 2;
}

api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& opts) {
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
  const uint64_t gpu_max = gpu_max_buffer_bytes();
  const bool river_root = s.tree.initial_street == Street::kRiver;
  const bool fits_gpu = gpu_max > 0 && est.bytes <= gpu_max;
  if (eo.backend == "hybrid") {
    if (gpu_max == 0)
      est.warnings.push_back("hybrid unavailable: no Metal device (the cpu backend will be used)");
    else if (!fits_gpu)
      est.warnings.push_back("hybrid unavailable: the arena (" + gib(est.bytes) +
                             ") exceeds the GPU buffer limit (" + gib(gpu_max) + ")");
    else if (river_root)
      est.warnings.push_back("river-root spot: hybrid runs CPU-only");
  }
  json d = {{"backend", eo.backend},
            {"isomorphism", eo.isomorphism},
            {"arena_bytes", est.bytes},
            {"gpu_max_buffer", gpu_max},
            {"fits_gpu", fits_gpu},
            {"gpu_used", eo.backend == "hybrid" && fits_gpu && !river_root},
            {"hands", json::array({s.hands[0].size(), s.hands[1].size()})},
            {"template_nodes", tree.size()},
            {"spot_key", r.spot_key}};
  est.details_json = canonical(d);
  return est;
}

}  // namespace gs::spot
