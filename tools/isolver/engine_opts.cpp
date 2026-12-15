#include "engine_opts.hpp"

#include <cstdint>
#include <optional>

#include "cli.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

gs::api::DiagnosticVec apply_spotdoc_defaults(const std::string& text, SolveSettings& s) {
  gs::api::DiagnosticVec errors;
  const nlohmann::json doc = nlohmann::json::parse(text, nullptr, false);
  if (doc.is_discarded() || !doc.is_object() || !doc.contains("schema") || !doc["schema"].is_string() ||
      doc["schema"].get<std::string>() != "gs.spotdoc/2")
    return errors;
  auto error = [&](const std::string& pointer, const std::string& message) {
    errors.push_back({2, pointer, message, 0});
  };
  // A whole number in [0, max]; anything else is an error, never a silent wrap (4294967297 iterations is
  // not 1 iteration).
  auto whole = [&](const nlohmann::json& v, const std::string& pointer, uint64_t max) -> std::optional<uint64_t> {
    if (v.is_number_unsigned() && v.get<uint64_t>() <= max) return v.get<uint64_t>();
    if (v.is_number_integer() && !v.is_number_unsigned())
      error(pointer, "must be >= 0, got " + v.dump());
    else if (v.is_number_unsigned())
      error(pointer, v.dump() + " is out of range (at most " + std::to_string(max) + ")");
    else
      error(pointer, "expected a whole number >= 0, got " + v.dump());
    return std::nullopt;
  };
  auto non_negative = [&](const nlohmann::json& v, const std::string& pointer) -> std::optional<double> {
    if (v.is_number() && v.get<double>() >= 0) return v.get<double>();
    error(pointer, "expected a number >= 0, got " + v.dump());
    return std::nullopt;
  };
  if (const auto e = doc.find("engine"); e != doc.end() && e->is_object()) {
    if (const auto id = e->find("engine_id"); id != e->end() && id->is_string()) {
      s.engine_id = *id;
      s.engine_given = true;
    }
    if (const auto t = e->find("threads"); t != e->end())
      if (const auto v = whole(*t, "/engine/threads", uint64_t(INT32_MAX))) s.threads = int32_t(*v);
    if (const auto p = e->find("perf"); p != e->end()) {
      if (*p == "background") s.perf = gs::api::Performance::kBackground;
      else if (*p == "max") s.perf = gs::api::Performance::kMax;
      else if (*p == "balanced") s.perf = gs::api::Performance::kBalanced;
      else error("/engine/perf", "expected \"background\", \"balanced\" or \"max\", got " + p->dump());
    }
    if (const auto o = e->find("options"); o != e->end() && o->is_object()) {
      if (const auto b = o->find("backend"); b != o->end() && b->is_string() && (*b == "cpu" || *b == "hybrid"))
        s.backend = *b;
      if (const auto i = o->find("isomorphism"); i != o->end() && i->is_boolean()) s.isomorphism = *i;
      s.doc_options = o->dump();
    }
  }
  if (const auto t = doc.find("targets"); t != doc.end() && t->is_object()) {
    if (const auto m = t->find("target_metric"); m != t->end())
      if (const auto v = non_negative(*m, "/targets/target_metric")) {
        s.targets.target_metric = *v;
        s.target_given = true;
      }
    if (const auto m = t->find("max_iterations"); m != t->end())
      if (const auto v = whole(*m, "/targets/max_iterations", UINT32_MAX)) s.targets.max_iterations = uint32_t(*v);
    if (const auto m = t->find("max_seconds"); m != t->end())
      if (const auto v = non_negative(*m, "/targets/max_seconds")) s.targets.max_seconds = *v;
  }
  return errors;
}

std::string parse_backend(const std::string& command, const std::string& v) {
  if (v == "cpu" || v == "hybrid") return v;
  if (v == "ref")
    throw UsageError(command, "--backend ref: the f64 reference solver is not an engine backend; use cpu or hybrid "
                              "(bench/solve --backend ref runs it)");
  throw UsageError(command, "--backend: expected cpu or hybrid, got '" + v + "'");
}

gs::api::Performance parse_perf(const std::string& command, const std::string& v) {
  if (v == "background") return gs::api::Performance::kBackground;
  if (v == "balanced") return gs::api::Performance::kBalanced;
  if (v == "max") return gs::api::Performance::kMax;
  throw UsageError(command, "--perf: expected background, balanced or max, got '" + v + "'");
}

gs::api::SaveMode parse_save_mode(const std::string& command, const std::string& v) {
  if (v == "standard") return gs::api::SaveMode::kStandard;
  if (v == "full") return gs::api::SaveMode::kFull;
  if (v == "lean") return gs::api::SaveMode::kLean;
  if (v == "no-rivers" || v == "no_rivers") return gs::api::SaveMode::kNoRivers;
  if (v == "no-turns" || v == "no_turns") return gs::api::SaveMode::kNoTurns;
  if (v == "preflop-only" || v == "preflop_only") return gs::api::SaveMode::kPreflopOnly;
  throw UsageError(command,
                   "--save: expected standard, full, lean, no-rivers, no-turns or preflop-only, got '" + v + "'");
}

const char* save_mode_name(gs::api::SaveMode m) {
  switch (m) {
    case gs::api::SaveMode::kFull: return "full";
    case gs::api::SaveMode::kStandard: return "standard";
    case gs::api::SaveMode::kLean: return "lean";
    case gs::api::SaveMode::kNoRivers: return "no-rivers";
    case gs::api::SaveMode::kNoTurns: return "no-turns";
    case gs::api::SaveMode::kPreflopOnly: return "preflop-only";
  }
  return "?";
}

const char* perf_name(gs::api::Performance p) {
  switch (p) {
    case gs::api::Performance::kBackground: return "background";
    case gs::api::Performance::kBalanced: return "balanced";
    case gs::api::Performance::kMax: return "max";
  }
  return "?";
}

gs::api::EngineOptions engine_options(const SolveSettings& s) {
  gs::api::EngineOptions o;
  o.engine_id = s.engine_id;
  o.threads = s.threads;
  o.perf = s.perf;
  nlohmann::ordered_json j = nlohmann::ordered_json::object();
  if (s.engine_id == "hu_postflop") {
    j["backend"] = s.backend;
    j["isomorphism"] = s.isomorphism;
    // MC11: a projected spot's document (isolver eval --project) names its source; the engine records it in the
    // solve's provenance. backend and isomorphism above may come from flags, so only this member is copied.
    if (!s.doc_options.empty()) {
      const auto d = nlohmann::ordered_json::parse(s.doc_options, nullptr, false);
      if (d.is_object() && d.contains("derived_from")) j["derived_from"] = d["derived_from"];
    }
  } else if (s.engine_id == "mw3_postflop") {
    if (!s.doc_options.empty()) {
      const auto d = nlohmann::ordered_json::parse(s.doc_options, nullptr, false);
      if (d.is_object()) j = d;
    }
    j.erase("backend");
    j["isomorphism"] = s.isomorphism;
  } else if (!s.doc_options.empty()) {
    const auto d = nlohmann::ordered_json::parse(s.doc_options, nullptr, false);
    if (d.is_object()) j = d;
  }
  if (!s.engine_json.empty()) {
    const auto x = nlohmann::ordered_json::parse(s.engine_json, nullptr, false);
    if (x.is_discarded() || !x.is_object()) throw Failure("--engine-json: not a JSON object");
    for (auto it = x.begin(); it != x.end(); ++it) j[it.key()] = it.value();
  }
  if (s.engine_id == "nlhe_mccfr") {
    if (s.no_autosave)
      j["checkpoint_file"] = "";
    else if (!s.autosave_default.empty() && !j.contains("checkpoint_file"))
      j["checkpoint_file"] = s.autosave_default;
  }
  o.engine_json = j.empty() ? std::string() : j.dump();
  return o;
}

std::string autosave_file(const gs::api::EngineOptions& o) {
  if (o.engine_id != "nlhe_mccfr" || o.engine_json.empty()) return {};
  const auto j = nlohmann::json::parse(o.engine_json, nullptr, false);
  if (!j.is_object()) return {};
  const auto f = j.find("checkpoint_file");
  return f != j.end() && f->is_string() ? f->get<std::string>() : std::string();
}

std::string default_engine_for(const std::string& normalized_spot_json) {
  const auto j = nlohmann::json::parse(normalized_spot_json, nullptr, false);
  if (j.is_object() && j.contains("start") && j["start"].is_object() && j["start"].contains("street") &&
      j["start"]["street"].is_string() && j["start"]["street"].get<std::string>() == "preflop")
    return "nlhe_mccfr";
  // MC14: a postflop spot of three seats is nlhe_mccfr's (abstracted three-way postflop).
  if (j.is_object() && j.contains("seats") && j["seats"].is_array() && j["seats"].size() == 3) return "nlhe_mccfr";
  // PL4b: a heads-up postflop PLO spot is the exact K-card engine's.
  if (j.is_object() && j.contains("game") && j["game"].is_object() && j["game"].contains("variant") &&
      j["game"]["variant"].is_string() && j["game"]["variant"].get<std::string>() != "nlhe")
    return "hu_postflop_omaha";
  return "hu_postflop";
}

}  // namespace isolver
