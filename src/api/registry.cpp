// Engine registry, estimate() and the gs.sol/1 open path of the facade.
#include <sys/sysctl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include "api/internal.hpp"
#include "api/stub/stub_backend.hpp"
#include "api/stub/stub_game.hpp"
#include "gpusolver/api/engine.hpp"
#include "gsol/hu_solution.hpp"

namespace gs::api {

namespace detail {

session::BackendFactory backend_factory() {
  return [](const std::string& engine_id, Status& out) -> std::unique_ptr<session::SolveBackend> {
    out = {};
    if (engine_id == "hu_postflop") return stub::make_stub_backend();
    if (engine_id == "hu_postflop_stub_warmup") return stub::make_stub_backend({8, true});  // tests
    if (engine_id == "hu_postflop_fixtures") return stub::make_stub_backend({15, false});  // dump_fixtures
    out = {Code::kNotFound, "unknown engine id: " + engine_id, ""};
    return nullptr;
  };
}

session::JobCoreOptions job_options(const std::string& engine_id) {
  session::JobCoreOptions o;
  if (engine_id == "hu_postflop_fixtures") {
    // Reproducible dumps: batches of 10 (= check_every, so every batch is measured) and simulated time at the
    // stub's nominal 8 ms per iteration; the backend still sleeps 15 ms per iteration so a poller can catch a
    // given iteration while Running.
    o.fixed_batch = 10;
    o.simulated_ms_per_iteration = 8;
  }
  return o;
}

uint64_t physical_memory() {
  uint64_t mem = 0;
  size_t len = sizeof mem;
  if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) != 0) return 0;
  return mem;
}

std::string json_raw_value(const std::string& j, const std::string& key) {
  const std::string pat = "\"" + key + "\"";
  size_t p = j.find(pat);
  while (p != std::string::npos) {
    size_t q = p + pat.size();
    while (q < j.size() && std::isspace(static_cast<unsigned char>(j[q]))) ++q;
    if (q < j.size() && j[q] == ':') {
      ++q;
      while (q < j.size() && std::isspace(static_cast<unsigned char>(j[q]))) ++q;
      if (q >= j.size()) return {};
      const char open = j[q];
      if (open == '{' || open == '[') {
        const char close = open == '{' ? '}' : ']';
        int depth = 0;
        bool in_str = false;
        for (size_t i = q; i < j.size(); ++i) {
          const char c = j[i];
          if (in_str) {
            if (c == '\\') ++i;
            else if (c == '"') in_str = false;
          } else if (c == '"') {
            in_str = true;
          } else if (c == open) {
            ++depth;
          } else if (c == close && --depth == 0) {
            return j.substr(q, i - q + 1);
          }
        }
        return {};
      }
      if (open == '"') {
        for (size_t i = q + 1; i < j.size(); ++i) {
          if (j[i] == '\\') ++i;
          else if (j[i] == '"') return j.substr(q, i - q + 1);
        }
        return {};
      }
      size_t e = q;
      while (e < j.size() && j[e] != ',' && j[e] != '}' && j[e] != ']' && !std::isspace(static_cast<unsigned char>(j[e])))
        ++e;
      return j.substr(q, e - q);
    }
    p = j.find(pat, p + 1);
  }
  return {};
}

Status read_sol_header(const std::string& file, SolHeader& out) {
  std::ifstream f(file, std::ios::binary);
  if (!f) return {Code::kIo, "cannot open " + file, ""};
  char magic[6];
  uint32_t version = 0;
  uint64_t len = 0;
  f.read(magic, 6);
  f.read(reinterpret_cast<char*>(&version), 4);
  f.read(reinterpret_cast<char*>(&len), 8);
  if (!f || std::memcmp(magic, "GSSOL\0", 6) != 0) return {Code::kFormat, "not a gs.sol file: " + file, ""};
  if (version != 1) return {Code::kFormat, "unsupported gs.sol version " + std::to_string(version), ""};
  if (len == 0 || len > (64u << 20)) return {Code::kFormat, "bad header length", ""};
  out.file = file;
  out.version = version;
  out.header_json.resize(size_t(len));
  f.read(out.header_json.data(), std::streamsize(len));
  if (!f) return {Code::kFormat, "truncated header", ""};
  out.body_offset = 18 + len;
  return {};
}

namespace {
// Header-only files written by the W0 stub backend ("stub": true, no sections) open on the stub; every other
// gs.sol/1 file goes through the real loader (E7a).
bool stub_file(const SolHeader& h) {
  return json_raw_value(h.header_json, "stub") == "true" || json_raw_value(h.header_json, "sections") == "[]";
}
}  // namespace

std::unique_ptr<session::SolveBackend> open_backend(const SolHeader& h, Status& out) {
  out = {};
  if (!stub_file(h)) return solfile::open_solution(h.file, out);
  std::string spot = json_raw_value(h.header_json, "spot");
  if (spot.empty() || spot.front() != '{') spot = stub::default_stub_spot_json();
  uint32_t it = 200;
  const std::string its = json_raw_value(h.header_json, "iterations");
  if (!its.empty()) it = uint32_t(std::max(1L, std::strtol(its.c_str(), nullptr, 10)));
  try {
    return stub::make_loaded_stub_backend(spot, it);
  } catch (const std::exception&) {
    return stub::make_loaded_stub_backend(stub::default_stub_spot_json(), it);
  }
}

uint64_t open_bytes_estimate(const SolHeader& h) {
  if (!stub_file(h)) return solfile::estimate_open_bytes(solfile::read_info(h.file));
  Status st;
  auto b = open_backend(h, st);
  return b ? b->memory_bytes() : 0;
}

}  // namespace detail

EngineInfoVec engines() noexcept {
  try {
    EngineInfo e;
    e.id = "hu_postflop";
    e.name = "Heads-up postflop (CFR)";
    e.version = "0.1.0-stub";
    e.caps.save_modes = 1u << uint32_t(SaveMode::kStandard);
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
    return {e};
  } catch (...) {
    return {};
  }
}

Estimate estimate(const std::string& spot_json, const EngineOptions& o) noexcept {
  Estimate est;
  try {
    stub::StubGame g(stub::parse_stub_spot(spot_json));
    const bool iso = o.engine_json.find("\"isomorphism\":false") == std::string::npos;
    const stub::StubCounts c = stub::stub_counts(g, iso);
    for (int s = 1; s < 4; ++s)
      if (c.boards[s] > 0) est.streets.push_back({Street(s), c.decisions[s], c.boards[s]});
    est.bytes = c.bytes;
    est.bytes_available = detail::physical_memory() / 2;
    est.fits_ram = est.bytes < uint64_t(0.7 * double(est.bytes_available));
    est.details_json = R"({"stub":true,"fits_gpu":true})";
  } catch (const std::invalid_argument& e) {
    est.status = {Code::kInvalidArgument, e.what(), ""};
  } catch (const std::bad_alloc&) {
    est.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    est.status = {Code::kInternal, "estimate failed", ""};
  }
  return est;
}

}  // namespace gs::api
