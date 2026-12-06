#include "engine_opts.hpp"

#include "cli.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

void apply_spotdoc_defaults(const std::string& text, SolveSettings& s) {
  const nlohmann::json doc = nlohmann::json::parse(text, nullptr, false);
  if (doc.is_discarded() || !doc.is_object() || doc.value("schema", "") != "gs.spotdoc/1") return;
  if (const auto e = doc.find("engine"); e != doc.end() && e->is_object()) {
    if (const auto id = e->find("engine_id"); id != e->end() && id->is_string()) s.engine_id = *id;
    if (const auto t = e->find("threads"); t != e->end() && t->is_number_integer() && *t >= 0) s.threads = *t;
    if (const auto p = e->find("perf"); p != e->end() && p->is_string()) {
      if (*p == "background") s.perf = gs::api::Performance::kBackground;
      else if (*p == "max") s.perf = gs::api::Performance::kMax;
      else if (*p == "balanced") s.perf = gs::api::Performance::kBalanced;
    }
    if (const auto o = e->find("options"); o != e->end() && o->is_object()) {
      if (const auto b = o->find("backend"); b != o->end() && b->is_string() && (*b == "cpu" || *b == "hybrid"))
        s.backend = *b;
      if (const auto i = o->find("isomorphism"); i != o->end() && i->is_boolean()) s.isomorphism = *i;
    }
  }
  if (const auto t = doc.find("targets"); t != doc.end() && t->is_object()) {
    if (const auto m = t->find("target_metric"); m != t->end() && m->is_number() && *m >= 0)
      s.targets.target_metric = *m;
    if (const auto m = t->find("max_iterations"); m != t->end() && m->is_number_unsigned())
      s.targets.max_iterations = m->get<uint32_t>();
    if (const auto m = t->find("max_seconds"); m != t->end() && m->is_number() && *m >= 0)
      s.targets.max_seconds = *m;
  }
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
  if (v == "no-rivers" || v == "no_rivers") return gs::api::SaveMode::kNoRivers;
  if (v == "no-turns" || v == "no_turns") return gs::api::SaveMode::kNoTurns;
  throw UsageError(command, "--save: expected standard, full, no-rivers or no-turns, got '" + v + "'");
}

const char* save_mode_name(gs::api::SaveMode m) {
  switch (m) {
    case gs::api::SaveMode::kFull: return "full";
    case gs::api::SaveMode::kStandard: return "standard";
    case gs::api::SaveMode::kNoRivers: return "no-rivers";
    case gs::api::SaveMode::kNoTurns: return "no-turns";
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
  nlohmann::ordered_json j;
  j["backend"] = s.backend;
  j["isomorphism"] = s.isomorphism;
  o.engine_json = j.dump();
  return o;
}

}  // namespace isolver
