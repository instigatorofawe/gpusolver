#include "session/hu_spot.hpp"

#include <cctype>
#include <stdexcept>

#include "session/json_lite.hpp"
#include "session/solve_backend.hpp"
#include "spot/spot.hpp"

namespace gs::session {

namespace {

using json::Value;

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

}  // namespace

// The real spot adapter (E4, src/spot): check_spot's rules, the full Pio size grammar and global options,
// rake and the chip unit. Errors carry their JSON pointer ("/seats: ..."); warnings are logged at Build.
HuSpot compile_hu_spot(const std::string& text) {
  const spot::CheckResult r = spot::check(text);
  if (const api::Diagnostic* e = r.first_error(); e && r.legacy)  // gs.spot/1: a file-format error
    throw BuildError(api::Code::kFormat, e->pointer + ": " + e->message);
  if (const api::Diagnostic* e = r.first_error())
    throw std::invalid_argument((e->pointer.empty() ? std::string("/") : e->pointer) + ": " + e->message);
  const spot::HuSpot& s = *r.hu;
  if (s.variant != Variant::kNlhe)  // PL4b: the engine's own variant check (plo.md §2.3)
    throw std::invalid_argument("/game/variant: " + spot::hu_variant_message(s.variant));
  HuSpot h;
  h.config = s.tree;
  h.board = s.board;
  for (int p = 0; p < 2; ++p) {
    h.range_text[size_t(p)] = s.ranges[size_t(p)].to_string();
    h.seat_ids[size_t(p)] = s.seat_id[size_t(p)];
    h.roles[size_t(p)] = p == 0 ? "OOP" : "IP";
    h.start_committed[size_t(p)] = s.start_committed[size_t(p)] / s.chip_unit;  // engine chips
  }
  h.spot_json = r.normalized_json;
  h.spot_key = r.spot_key;
  for (const api::Diagnostic& d : r.diagnostics)
    if (d.severity == 1) h.warnings.push_back(d.pointer + ": " + d.message);
  return h;
}

HuEngineOptions parse_hu_engine_options(const std::string& text) {
  HuEngineOptions o;
  if (trim(text).empty()) return o;
  const Value v = json::parse(text);
  if (!v.is_object()) throw std::invalid_argument("engine options: a JSON object is required");
  if (const Value* b = v.opt("backend")) {
    if (!b->is_string() || (b->str != "hybrid" && b->str != "cpu"))
      throw std::invalid_argument("engine options: backend must be \"hybrid\" or \"cpu\"");
    o.backend = b->str;
  }
  if (const Value* i = v.opt("isomorphism"); i && i->is_bool()) o.isomorphism = i->b;
  if (const Value* f = v.opt("gpu_fraction"); f && f->is_number()) o.gpu_fraction = f->num;
  if (const Value* t = v.opt("_test_fail_hybrid"); t && t->is_bool()) o.test_fail_hybrid = t->b;
  if (const Value* r = v.opt("_resume_file"); r && r->is_string()) o.resume_file = r->str;
  return o;
}

}  // namespace gs::session
