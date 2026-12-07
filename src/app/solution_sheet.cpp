#include "app/solution_sheet.hpp"

#include <cmath>
#include <nlohmann/json.hpp>

#include "app/format.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

json parse_object(const std::string& text) {
  json j = json::parse(text, nullptr, false);
  return j.is_object() ? j : json::object();
}

double number(const json& j, const char* key, double fallback = NAN) {
  const auto it = j.find(key);
  return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}

std::string string_of(const json& j, const char* key) {
  const auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// The headers come from files on disk: a nested member of the wrong type reads as empty, never throws.
json object_at(const json& j, const char* key) {
  const auto it = j.is_object() ? j.find(key) : j.end();
  return it != j.end() && it->is_object() ? *it : json::object();
}

json array_at(const json& j, const char* key) {
  const auto it = j.is_object() ? j.find(key) : j.end();
  return it != j.end() && it->is_array() ? *it : json::array();
}

// Spot facts of a gs.spot/1 object: board, pot, stacks.
void spot_rows(const json& spot, std::vector<SheetRow>& rows) {
  const json start = object_at(spot, "start");
  if (const std::string b = string_of(start, "board"); !b.empty()) rows.push_back({"Board", b});
  if (const double pot = number(start, "pot"); std::isfinite(pot)) rows.push_back({"Pot", NumberFormat::fixed(pot, 1)});
  std::string stacks;
  for (const json& p : array_at(spot, "players")) {
    if (!p.is_object()) continue;
    const double st = number(p, "stack");
    if (!std::isfinite(st)) continue;
    std::string id = string_of(p, "id");
    if (id.empty()) id = "?";
    stacks += (stacks.empty() ? "" : " / ") + id + " " + NumberFormat::fixed(st, 1);
  }
  if (!stacks.empty()) rows.push_back({"Stacks", stacks});
}

}  // namespace

std::vector<SaveSolutionSheet::Mode> save_solution_modes() {
  // What the reference product saves, by content: full trees (with the solver state, so solving and node
  // locking go on), small trees (rivers dropped) and very small trees (turns dropped); its docs, saving_trees.
  // Standard keeps every street but not the solver state. The names describe the content; the reference
  // product's size words stay in brackets so its users find their mode.
  return {
      {"Standard",
       "All strategies (16-bit) and the root values. Opens for browsing; to solve on, use Edit Spot as New.",
       true, true},
      {"Full", "Coming in v0.2: also the regrets, so the solve can continue exactly and nodes can be locked.",
       false, false},
      {"No rivers (small)", "Coming in v0.3: the river strategies are left out and re-solved on demand.", false,
       false},
      {"No turns (very small)",
       "Coming in v0.3: the turn and river strategies are left out and re-solved on demand.", false, false},
  };
}

SaveSolutionSheet save_solution_sheet(const Workspace& w, const std::filesystem::path& folder) {
  SaveSolutionSheet s;
  const JobModel& job = w.job();
  s.message = "Save the solve of “" + w.document().doc().title() + "”";
  const JobModel::Stats st = job.stats();
  std::string solve = st.iteration.empty() ? "not started" : "iteration " + st.iteration;
  solve += ", " + std::string(state_name(job.state()));
  if (!st.stop_reason.empty()) solve += " (" + st.stop_reason + ")";
  s.rows.push_back({"Solve", solve});
  if (!st.exploitability.empty())
    s.rows.push_back({"Exploitability", st.exploitability + (st.exploitability_chips.empty()
                                                                 ? std::string()
                                                                 : "  (" + st.exploitability_chips + ")")});
  if (!st.elapsed.empty()) s.rows.push_back({"Elapsed", st.elapsed});
  if (!st.backend.empty()) s.rows.push_back({"Backend", st.backend});
  if (job.is_solving()) s.rows.push_back({"Note", "The solve stops before it is saved"});
  if (!folder.empty()) s.rows.push_back({"Folder", folder.string()});
  s.modes = save_solution_modes();
  s.note = "Standard is the only mode in v0.1. The file name is asked next.";
  s.can_save = w.can("file.save_solution") && !job.saving() && !w.awaiting_save();
  return s;
}

OpenSolutionInfo open_solution_info(const SolutionLoader& l) {
  using P = SolutionLoader::Phase;
  OpenSolutionInfo o;
  o.title = l.file().filename().string();
  o.busy = l.busy();
  o.failed = l.phase() == P::kFailed;
  switch (l.phase()) {
    case P::kIdle: o.phase = ""; break;
    case P::kProbing: o.phase = "Reading the header…"; break;
    case P::kNeedsConfirmation: o.phase = "Waiting for confirmation: the file may not fit in memory"; break;
    case P::kOpening: o.phase = "Opening (rebuilding the solver and loading the strategies)…"; break;
    case P::kOpen: o.phase = "Open (read-only)"; break;
    case P::kFailed: o.phase = "Failed"; break;
  }
  if (o.failed) o.error = l.status_text();
  const auto& probe = l.probe();
  if (!probe.status.ok() || probe.header_json.empty()) return o;
  const json h = parse_object(probe.header_json);
  const json spot = object_at(h, "spot");
  const json prov = object_at(h, "provenance");
  const json metrics = object_at(prov, "metrics");
  spot_rows(spot, o.rows);
  if (const double it = number(prov, "iterations"); std::isfinite(it))
    o.rows.push_back({"Solved", NumberFormat::thousands(int64_t(it)) + " iterations"});
  if (const double e = number(metrics, "exploitability_pct"); std::isfinite(e)) {
    std::string v = NumberFormat::fixed(e, 2) + "% pot";
    if (const double c = number(metrics, "exploitability_chips"); std::isfinite(c))
      v += "  (" + NumberFormat::fixed(c, 2) + " chips)";
    o.rows.push_back({"Exploitability", v});
  }
  if (const std::string b = string_of(prov, "backend"); !b.empty()) o.rows.push_back({"Backend", b});
  if (const std::string m = string_of(h, "save_mode"); !m.empty()) o.rows.push_back({"Mode", m});
  if (const std::string c = string_of(prov, "created"); !c.empty()) o.rows.push_back({"Saved", c});
  o.fits = probe.fits_ram;
  if (probe.open_bytes > 0)
    o.memory = std::string(probe.fits_ram ? "Opening needs " : "Not enough free memory: opening needs ") +
               NumberFormat::bytes(probe.open_bytes) + " (v0.1 rebuilds the solver)";
  return o;
}

std::string browse_banner(const SolutionLoader& l) {
  std::string b = l.file().filename().string() + "  ·  read-only";
  const auto& probe = l.probe();
  if (probe.status.ok() && !probe.header_json.empty()) {
    const json h = parse_object(probe.header_json);
    const json prov = object_at(h, "provenance");
    if (const double it = number(prov, "iterations"); std::isfinite(it))
      b += "  ·  it " + NumberFormat::thousands(int64_t(it));
    if (const double e = number(object_at(prov, "metrics"), "exploitability_pct"); std::isfinite(e))
      b += "  ·  " + NumberFormat::fixed(e, 2) + "% pot";
  }
  return b;
}

}  // namespace gs::app
