// gs.locks/1 documents: see locks_doc.hpp.
#include "session/locks_doc.hpp"

#include <cmath>
#include <cstdio>

#include "gpusolver/combos.hpp"
#include "session/json_lite.hpp"

namespace gs::session::locks_doc {

namespace {

ParsedLock parse_lock_entry(const json::Value& l, const std::string& at) {
  if (!l.is_object()) throw DocError("gs.locks: a lock must be an object", at);
  ParsedLock p;
  const json::Value* path = l.opt("path");
  if (!path || !path->is_string()) throw DocError("gs.locks: path must be a string", at + "/path");
  p.path = path->str;
  if (const json::Value* ar = l.opt("all_runouts")) {
    if (!ar->is_bool()) throw DocError("gs.locks: all_runouts must be a boolean", at + "/all_runouts");
    p.all_runouts = ar->b;
  }
  if (const json::Value* lk = l.opt("lock")) {
    if (!lk->is_bool()) throw DocError("gs.locks: lock must be a boolean", at + "/lock");
    p.lock = lk->b;
  }
  if (const json::Value* acts = l.opt("actions")) {
    if (!acts->is_array()) throw DocError("gs.locks: actions must be an array of strings", at + "/actions");
    for (const json::Value& a : acts->arr) {
      if (!a.is_string()) throw DocError("gs.locks: actions must be an array of strings", at + "/actions");
      p.actions.push_back(a.str);
    }
  }
  const json::Value* st = l.opt("strategy");
  if (!st || !st->is_array() || st->arr.empty())
    throw DocError("gs.locks: strategy must be an array of action rows", at + "/strategy");
  for (size_t a = 0; a < st->arr.size(); ++a) {
    const json::Value& row = st->arr[a];
    const std::string rp = at + "/strategy/" + std::to_string(a);
    if (!row.is_array() || row.arr.size() != size_t(kNumCombos))
      throw DocError("gs.locks: a strategy row must have 1326 numbers", rp);
    std::vector<float> r(static_cast<size_t>(kNumCombos), 0.f);
    for (int c = 0; c < kNumCombos; ++c) {
      const json::Value& x = row.arr[size_t(c)];
      // Finite as the solver stores them (float): a double above FLT_MAX would become +inf.
      if (!x.is_number() || !std::isfinite(x.num) || x.num < 0 || !std::isfinite(float(x.num)))
        throw DocError("gs.locks: strategy values must be finite (as float) and >= 0",
                       rp + "/" + std::to_string(c));
      r[size_t(c)] = float(x.num);
    }
    p.rows.push_back(std::move(r));
  }
  // Each combo's row sum, in float and action order as Solver::set_locks normalizes it, must stay finite.
  for (int c = 0; c < kNumCombos; ++c) {
    float sum = 0;
    for (size_t a = 0; a < p.rows.size(); ++a) {
      sum = a == 0 ? p.rows[a][size_t(c)] : sum + p.rows[a][size_t(c)];
      if (!std::isfinite(sum))
        throw DocError("gs.locks: a combo's strategy values must sum to a finite float",
                       at + "/strategy/" + std::to_string(a) + "/" + std::to_string(c));
    }
  }
  if (const json::Value* cm = l.opt("combos")) {
    if (!cm->is_array() || cm->arr.size() != size_t(kNumCombos))
      throw DocError("gs.locks: combos must have 1326 flags", at + "/combos");
    p.combos.resize(size_t(kNumCombos));
    for (int c = 0; c < kNumCombos; ++c) {
      const json::Value& x = cm->arr[size_t(c)];
      if (x.is_bool()) p.combos[size_t(c)] = x.b;
      else if (x.is_number() && (x.num == 0 || x.num == 1)) p.combos[size_t(c)] = x.num != 0;
      else throw DocError("gs.locks: combos flags must be 0 / 1 or booleans", at + "/combos/" + std::to_string(c));
    }
  }
  return p;
}

}  // namespace

ParsedDoc parse_doc(const std::string& text) {
  json::Value v;
  try {
    v = json::parse(text);
  } catch (const std::invalid_argument& e) {
    throw DocError(std::string("gs.locks: ") + e.what(), "");
  }
  if (!v.is_object()) throw DocError("gs.locks: the document must be a JSON object", "");
  const json::Value* schema = v.opt("schema");
  if (!schema || !schema->is_string() || schema->str != "gs.locks/1")
    throw DocError("gs.locks: schema must be \"gs.locks/1\"", "/schema");
  ParsedDoc d;
  if (const json::Value* iso = v.opt("isomorphism")) {
    if (!iso->is_string() || (iso->str != "reject" && iso->str != "apply_to_class"))
      throw DocError("gs.locks: isomorphism must be \"reject\" or \"apply_to_class\"", "/isomorphism");
    d.apply_to_class = iso->str == "apply_to_class";
  }
  const json::Value* locks = v.opt("locks");
  if (!locks || !locks->is_array()) throw DocError("gs.locks: locks must be an array", "/locks");
  for (size_t i = 0; i < locks->arr.size(); ++i) {
    const std::string at = "/locks/" + std::to_string(i);
    try {
      d.locks.push_back(parse_lock_entry(locks->arr[i], at));
    } catch (const DocError& e) {
      ParsedLock bad;
      bad.error = api::Status{api::Code::kInvalidArgument, e.what(), e.pointer};
      d.locks.push_back(std::move(bad));
    }
  }
  return d;
}

// The normalized document (stored in saves and returned by get_locks): compact, floats round-trip (%.9g).
std::string normalized_json(const ParsedDoc& d) {
  std::string o = "{\"isomorphism\":";
  o += d.apply_to_class ? "\"apply_to_class\"" : "\"reject\"";
  o += ",\"locks\":[";
  char buf[32];
  for (size_t i = 0; i < d.locks.size(); ++i) {
    const ParsedLock& l = d.locks[i];
    if (i) o += ',';
    o += "{";
    if (!l.actions.empty()) {
      o += "\"actions\":[";
      for (size_t a = 0; a < l.actions.size(); ++a) o += (a ? "," : "") + json::quote(l.actions[a]);
      o += "],";
    }
    o += std::string("\"all_runouts\":") + (l.all_runouts ? "true" : "false");
    if (!l.combos.empty()) {
      o += ",\"combos\":[";
      for (int c = 0; c < kNumCombos; ++c) o += (c ? "," : "") + std::string(l.combos[size_t(c)] ? "1" : "0");
      o += "]";
    }
    o += ",\"path\":" + json::quote(l.path) + ",\"strategy\":[";
    for (size_t a = 0; a < l.rows.size(); ++a) {
      o += a ? ",[" : "[";
      for (int c = 0; c < kNumCombos; ++c) {
        std::snprintf(buf, sizeof buf, "%.9g", double(l.rows[a][size_t(c)]));
        if (c) o += ',';
        o += buf;
      }
      o += "]";
    }
    o += "]}";
  }
  return o + "],\"schema\":\"gs.locks/1\"}";
}

bool locked_combo(const ParsedLock& l, int c) {
  if (!l.combos.empty() && !l.combos[size_t(c)]) return false;
  double sum = 0;
  for (size_t a = 0; a < l.rows.size(); ++a) sum += l.rows[a][size_t(c)];
  return sum > 0;
}

}  // namespace gs::session::locks_doc
