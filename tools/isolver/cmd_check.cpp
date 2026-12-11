// isolver check: gs.spot/2 validation (check_spot) and the memory estimate (estimate).
#include <cstdio>
#include <optional>
#include <string>

#include "cli.hpp"
#include "engine_opts.hpp"
#include "gpusolver/api/engine.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver check SPOT [--json] [--engine ID] [--backend cpu|hybrid] [--no-isomorphism]\n"
    "\n"
    "Validates a gs.spot/2 file (or an .ispot document holding one; '-' reads stdin) and estimates the\n"
    "memory a solve needs. Diagnostics name the spot field as a JSON pointer. An .ispot's engine options\n"
    "are the defaults of the estimate, as in solve; the flags override them.\n"
    "\n"
    "Options:\n"
    "  --json               machine-readable report on stdout\n"
    "  --engine ID          engine the estimate assumes (default: from the spot, as solve picks it:\n"
    "                       nlhe_mccfr for a preflop-rooted spot, hu_postflop_omaha for a PLO spot,\n"
    "                       else hu_postflop)\n"
    "  --backend B          backend the estimate assumes: hybrid (default) or cpu\n"
    "  --no-isomorphism     estimate without suit isomorphism\n"
    "  -h, --help           show this help\n"
    "\n"
    "Exit codes: 0 valid (warnings allowed), 1 invalid spot or unreadable file, 2 usage error.\n";

using ojson = nlohmann::ordered_json;

ojson diagnostics_json(const gs::api::DiagnosticVec& ds) {
  ojson a = ojson::array();
  for (const auto& d : ds) {
    ojson o;
    o["severity"] = severity_name(d.severity);
    o["pointer"] = d.pointer;
    o["message"] = d.message;
    if (d.line > 0) o["line"] = d.line;
    a.push_back(o);
  }
  return a;
}

ojson status_json(const gs::api::Status& s) {
  ojson o;
  o["code"] = code_name(s.code);
  o["message"] = s.message;
  o["location"] = s.location;
  return o;
}

}  // namespace

int cmd_check(int argc, char** argv, int first) {
  const Args a = parse_args("check", argc, argv, first,
                            {{"json", false}, {"engine", true}, {"backend", true}, {"no-isomorphism", false}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  if (a.positional.size() != 1) throw UsageError("check", "expected one spot file");
  const std::string file = a.positional[0];
  SolveSettings s;
  std::optional<std::string> backend;
  if (const auto b = a.get("backend")) backend = parse_backend("check", *b);
  const bool as_json = a.flag("json");

  // Settings as solve makes them (defaults < .ispot document < flags), so the estimate is the solve's.
  const std::string text = read_input(file);
  const gs::api::DiagnosticVec doc_errors = apply_spotdoc_defaults(text, s);
  if (backend) s.backend = *backend;
  if (const auto e = a.get("engine")) {
    s.engine_id = *e;
    s.engine_given = true;
  }
  if (a.flag("no-isomorphism")) s.isomorphism = false;
  gs::api::SpotCheck c = gs::api::check_spot(text);
  c.diagnostics.insert(c.diagnostics.end(), doc_errors.begin(), doc_errors.end());
  int errors = 0;
  for (const auto& d : c.diagnostics) errors += d.severity >= 2;
  bool valid = c.status.ok() && errors == 0;
  gs::api::Estimate est;
  if (valid && !s.engine_given) s.engine_id = default_engine_for(c.normalized_json);  // as solve picks it
  const bool preflop = s.engine_id == "nlhe_mccfr" || s.engine_id == "pushfold_exact";
  const bool plo = s.engine_id == "hu_postflop_omaha";  // PL4b: no backend or isomorphism options
  if (valid) est = gs::api::estimate(text, engine_options(s));
  // Engine options solve would refuse: an error here too. PL4b: so is every hu_postflop_omaha refusal
  // (check_spot does not evaluate PLO ranges: a range with no hand left on the board is the estimate's
  // error), and an engine that does not solve the spot's variant.
  if (valid && est.status.code == gs::api::Code::kInvalidArgument &&
      (plo || est.status.location == "/game/variant" ||
       (preflop && est.status.location.rfind("/engine", 0) == 0))) {
    c.diagnostics.push_back({2, est.status.location, est.status.message, 0});
    ++errors;
    valid = false;
  }

  if (as_json) {
    ojson r;
    r["file"] = file;
    r["valid"] = valid;
    r["status"] = status_json(c.status);
    r["spot_key"] = c.spot_key;
    r["diagnostics"] = diagnostics_json(c.diagnostics);
    if (valid) {
      ojson e;
      e["status"] = status_json(est.status);
      e["engine"] = s.engine_id;
      if (!preflop && !plo) {
        e["backend"] = s.backend;
        e["isomorphism"] = s.isomorphism;
      }
      e["bytes"] = est.bytes;
      e["bytes_available"] = est.bytes_available;
      e["fits_ram"] = est.fits_ram;
      ojson streets = ojson::array();
      for (const auto& st : est.streets)
        streets.push_back({{"street", street_name(st.street)}, {"decisions", st.decisions}, {"boards", st.boards}});
      e["streets"] = streets;
      e["warnings"] = est.warnings;
      const ojson details = ojson::parse(est.details_json, nullptr, false);
      e["details"] = details.is_discarded() ? ojson(est.details_json) : details;
      r["estimate"] = e;
      const ojson normalized = ojson::parse(c.normalized_json, nullptr, false);
      if (!normalized.is_discarded()) r["normalized"] = normalized;
    } else {
      r["estimate"] = nullptr;
    }
    std::printf("%s\n", r.dump(2).c_str());
    return valid ? kExitOk : kExitError;
  }

  print_diagnostics(file, c.diagnostics, true, true);
  if (!c.status.ok() && errors == 0) std::fprintf(stderr, "%s: error: %s\n", file.c_str(), status_text(c.status).c_str());
  if (!valid) {
    std::printf("%s: invalid spot\n", file.c_str());
    return kExitError;
  }
  std::printf("%s: valid gs.spot/2, spot key %s\n", file.c_str(), c.spot_key.c_str());
  if (!est.status.ok()) {
    std::printf("estimate: %s\n", status_text(est.status).c_str());
    return kExitOk;
  }
  for (const auto& st : est.streets)
    std::printf("  %-5s %8lld decision nodes  %8lld boards\n", street_name(st.street).c_str(),
                static_cast<long long>(st.decisions), static_cast<long long>(st.boards));
  if (preflop || plo)
    std::printf("memory: %s (%s, %s available; engine %s)\n", fmt_bytes(est.bytes).c_str(),
                est.fits_ram ? "fits" : "does NOT fit", fmt_bytes(est.bytes_available).c_str(), s.engine_id.c_str());
  else
    std::printf("memory: %s (%s, %s available; %s backend, isomorphism %s)\n", fmt_bytes(est.bytes).c_str(),
                est.fits_ram ? "fits" : "does NOT fit", fmt_bytes(est.bytes_available).c_str(), s.backend.c_str(),
                s.isomorphism ? "on" : "off");
  for (const auto& w : est.warnings) std::printf("warning: %s\n", w.c_str());
  return kExitOk;
}

}  // namespace isolver
