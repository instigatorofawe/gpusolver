// Engine registry, estimate() and the gs.sol/2 open path of the facade.

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "api/internal.hpp"
#include "gpusolver/platform.hpp"
#include "api/stub/mccfr_stub.hpp"
#include "api/stub/omaha_stub.hpp"
#include "api/stub/stub_backend.hpp"
#include "api/stub/stub_game.hpp"
#include "gpusolver/api/engine.hpp"
#include "spot/spot.hpp"
#include "gsol/gsol.hpp"
#include "gsol/hu_solution.hpp"
#include "gsol/omaha_sol.hpp"
#include "mccfr_engine/flop_backend.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "mccfr_engine/variant_backend.hpp"
#include "mw3/mw3_backend.hpp"
#include "session/hu_backend.hpp"
#include "session/omaha_backend.hpp"

namespace gs::api {

namespace detail {

session::BackendFactory backend_factory() {
  return [](const std::string& engine_id, Status& out) -> std::unique_ptr<session::SolveBackend> {
    out = {};
    if (engine_id == "hu_postflop") return std::make_unique<session::HuBackend>();
    if (engine_id == spot::kOmahaEngineId) return std::make_unique<session::OmahaBackend>();  // PL4b
    // MC6: the preflop engines (src/mccfr_engine).
    if (engine_id == mccfr_engine::kNlheMccfrId) return mccfr_engine::make_mccfr_backend();
    if (engine_id == mccfr_engine::kPushfoldExactId) return mccfr_engine::make_pushfold_backend();
    if (engine_id == mw3::kMw3EngineId) return mw3::make_mw3_backend();
    if (engine_id == "hu_postflop_stub") return stub::make_stub_backend();                 // tests
    if (engine_id == "hu_postflop_stub_warmup") return stub::make_stub_backend({8, true});  // tests
    if (engine_id == "hu_postflop_fixtures") return stub::make_stub_backend({15, false});  // dump_fixtures
    // MC0 (docs/design/mccfr.md §9): the synthetic N-seat preflop engine; not listed by engines() (the real
    // nlhe_mccfr is, MC6). Tests and the C7 fixtures use it; the fixtures id for dump_fixtures.
    if (engine_id == "nlhe_mccfr_stub") return stub::make_mccfr_stub_backend();
    if (engine_id == "nlhe_mccfr_fixtures") return stub::make_mccfr_stub_backend({15});
    if (engine_id == "hu_postflop_omaha_stub") return stub::make_omaha_stub_backend({false, 2, false});
    if (engine_id == "hu_postflop_omaha_stub_blueprint") return stub::make_omaha_stub_backend({true, 2, false});
    out = {Code::kNotFound, "unknown engine id: " + engine_id, ""};
    return nullptr;
  };
}

session::JobCoreOptions job_options(const std::string& engine_id) {
  session::JobCoreOptions o;
  if (engine_id == "hu_postflop_fixtures" || engine_id == "nlhe_mccfr_fixtures") {
    // Reproducible dumps: batches of 10 (= check_every, so every batch is measured) and simulated time at the
    // stub's nominal 8 ms per iteration; the backend still sleeps 15 ms per iteration so a poller can catch a
    // given iteration while Running.
    o.fixed_batch = 10;
    o.simulated_ms_per_iteration = 8;
  }
  return o;
}

uint64_t physical_memory() { return platform::physical_memory_bytes(); }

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
  if (version == 1) return {Code::kFormat, solfile::kLegacyMessage, ""};  // MC0b: gs.sol/1 is gone
  if (version != solfile::kVersion) return {Code::kFormat, "unsupported gs.sol version " + std::to_string(version), ""};
  if (len == 0 || len > (64u << 20)) return {Code::kFormat, "bad header length", ""};
  out.file = file;
  out.version = version;
  out.header_json.resize(size_t(len));
  f.read(out.header_json.data(), std::streamsize(len));
  if (!f) return {Code::kFormat, "truncated header", ""};
  out.body_offset = 18 + len;
  return {};
}

// Header-only files written by the W0 stub backend ("stub": true, no sections) open on the stub; every other
// gs.sol/2 file goes through the real loader (E7a).
bool is_stub_file(const SolHeader& h) {
  return json_raw_value(h.header_json, "stub") == "true" || json_raw_value(h.header_json, "sections") == "[]";
}
namespace {
bool stub_file(const SolHeader& h) { return is_stub_file(h); }
}  // namespace

namespace {
bool is_flop3_file(const SolHeader& h) {  // MC14: nlhe_mccfr's standalone three-way postflop spots
  return json_raw_value(h.header_json, "game") == std::string("\"") + mccfr_engine::kGameNlhePostflop3 + "\"";
}
}  // namespace

namespace {
bool is_variant_file(const SolHeader& h) {  // PL8 second slice: nlhe_mccfr's Omaha preflop files (plo4_preflop, ...)
  const std::string g = json_raw_value(h.header_json, "game");
  return g.size() > 2 && mccfr_engine::variant_of_preflop_game(g.substr(1, g.size() - 2)).has_value();
}
}  // namespace

// PL5: exact heads-up PLO solutions (game hu_postflop_omaha), opened by the PLO engine's backend.
bool is_omaha_file(const SolHeader& h) {
  return json_raw_value(h.header_json, "game") == std::string("\"") + solfile::kGameHuPostflopOmaha + "\"";
}

// Exact three-way postflop NLHE solutions (game mw3_postflop).
bool is_mw3_file(const SolHeader& h) {
  return json_raw_value(h.header_json, "game") == std::string("\"") + mw3::kGameMw3Postflop + "\"";
}

// nlhe_mccfr / pushfold_exact files: nlhe_preflop, nlhe_blueprint (MC10), nlhe_postflop3 (MC14), plo*_preflop (PL8)
bool is_preflop_file(const SolHeader& h) {
  const std::string g = json_raw_value(h.header_json, "game");
  return g == std::string("\"") + mccfr_engine::kGameNlhePreflop + "\"" ||
         g == std::string("\"") + mccfr_engine::kGameNlheBlueprint + "\"" || is_flop3_file(h) || is_variant_file(h);
}

std::unique_ptr<session::SolveBackend> open_backend(const SolHeader& h, Status& out, bool browse_only,
                                                    const std::string& abstraction_file) {
  out = {};
  if (is_flop3_file(h)) return mccfr_engine::open_flop3_solution(h.file, out, abstraction_file);  // MC14
  if (is_variant_file(h)) return mccfr_engine::open_variant_solution(h.file, out);                  // PL8
  if (is_preflop_file(h)) return mccfr_engine::open_preflop_solution(h.file, out, abstraction_file);  // MC6, UA1
  if (is_omaha_file(h)) {
    if (stub_file(h)) {
      std::string spot = json_raw_value(h.header_json, "spot");
      auto b = stub::make_omaha_stub_backend({false, 0, false});
      session::BuildRequest req;
      req.spot_json = spot;
      try {
        b->build(req, [](const std::string&) {}, [](const std::string&) {});
        return b;
      } catch (const std::exception& e) {
        out = {Code::kFormat, e.what(), h.file};
        return nullptr;
      }
    }
    return session::open_omaha_solution(h.file, out);  // PL5: always browse-only
  }
  if (is_mw3_file(h)) return mw3::open_mw3_solution(h.file, out, browse_only);
  if (!stub_file(h)) {
    solfile::OpenOptions o;
    o.browse_only = browse_only;
    return solfile::open_solution(h.file, out, o);
  }
  std::string spot = json_raw_value(h.header_json, "spot");
  if (spot.empty() || spot.front() != '{') spot = stub::default_stub_spot_json();
  uint32_t it = 200;
  const std::string its = json_raw_value(h.header_json, "iterations");
  if (!its.empty()) it = uint32_t(std::max(1L, std::strtol(its.c_str(), nullptr, 10)));
  const bool full = json_raw_value(h.header_json, "save_mode") == "\"full\"";
  // UA2: the stub's own saves carry provenance.derived_from; the opened solution reports it again.
  const std::string prov = json_raw_value(h.header_json, "provenance");
  const std::string df = prov.empty() || prov.front() != '{' ? std::string() : json_raw_value(prov, "derived_from");
  const std::string eng = df.empty() || df.front() != '{' ? std::string() : "{\"derived_from\":" + df + "}";
  try {
    return stub::make_loaded_stub_backend(spot, it, full, eng);
  } catch (const std::exception&) {
    return stub::make_loaded_stub_backend(stub::default_stub_spot_json(), it, full);
  }
}

uint64_t open_bytes_estimate(const SolHeader& h, bool browse_only) {
  if (is_flop3_file(h)) {  // MC14: the strategy tables (f32, about the file's size unpacked) and the bucket tables
    std::error_code ec;
    const auto n = std::filesystem::file_size(h.file, ec);
    return (ec ? 0 : 4 * uint64_t(n)) + (uint64_t(64) << 20);
  }
  if (is_preflop_file(h)) return mccfr_engine::preflop_open_bytes(h.file);
  if (is_omaha_file(h)) return session::OmahaBackend::open_bytes(h.file);  // PL5: browse-only either way
  if (is_mw3_file(h)) return mw3::mw3_open_bytes(h.file, browse_only);
  if (!stub_file(h)) return solfile::estimate_open_bytes(solfile::read_info(h.file), browse_only);
  Status st;
  auto b = open_backend(h, st);
  return b ? b->memory_bytes() : 0;
}

}  // namespace detail

EngineInfoVec engines() noexcept {
  try {
    EngineInfo e = spot::hu_engine_info();
    e.caps.runouts = true;  // E9: Solution::runouts (src/api/v02_queries.cpp)
    // E10: node locking (Job::check_locks / apply_locks) and the per-seat best-response gains of locked solves
    // (Targets::target_seat).
    e.caps.node_locking = true;
    e.metrics.push_back({"gain_pct_seat0", "Best-response gain seat 0", "% pot", true});
    e.metrics.push_back({"gain_pct_seat1", "Best-response gain seat 1", "% pot", true});
    // MC6: the registry table (mccfr.md §7): the heads-up postflop engine, then the preflop engines; PL4b:
    // the exact heads-up PLO engine last (pl4.md §11.3).
    return {e, mccfr_engine::nlhe_mccfr_info(), mccfr_engine::pushfold_exact_info(),
            spot::omaha_engine_info(), mw3::mw3_engine_info()};
  } catch (...) {
    return {};
  }
}

Estimate estimate(const std::string& spot_json, const EngineOptions& o) noexcept {
  Estimate est;
  try {
    if (o.engine_id == mccfr_engine::kNlheMccfrId || o.engine_id == mccfr_engine::kPushfoldExactId)
      return mccfr_engine::estimate(spot_json, o);
    if (o.engine_id == spot::kOmahaEngineId || o.engine_id == "hu_postflop_omaha_stub" ||
        o.engine_id == "hu_postflop_omaha_stub_blueprint")
      return spot::estimate_omaha(spot_json, o);  // PL4b / PL6x stub
    if (o.engine_id == mw3::kMw3EngineId) return mw3::estimate_mw3(spot_json, o);
    return spot::estimate(spot_json, o);
  } catch (const std::bad_alloc&) {
    est.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    est.status = {Code::kInternal, std::string("estimate failed: ") + e.what(), ""};
  } catch (...) {
    est.status = {Code::kInternal, "estimate failed", ""};
  }
  return est;
}

}  // namespace gs::api
